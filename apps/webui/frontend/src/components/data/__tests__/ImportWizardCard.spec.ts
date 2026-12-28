import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { nextTick } from 'vue'
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import { DOMWrapper, mount, flushPromises } from '@vue/test-utils'
import type { VueWrapper } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import ImportWizardCard from '../ImportWizardCard.vue'
import { dataImportApi } from '@/api/dataImport'
import { dataProvidersApi } from '@/api/dataProviders'
import { ApiError, ApiTimeoutError } from '@/api/client'
import { useDataImportStore } from '@/stores/dataImport'
import { runDataRecovery } from '@/composables/dataRecovery'
import { useToastStore } from '@/stores/toast'
import type { ProviderView } from '@/types/dataProvider'
import type {
  CommitImportBatchResponse,
  ImportBatchDetailResponse,
  ImportBatchHeader,
  ImportPreview,
} from '@/types/dataImport'
// 样式规则文本断言（jsdom 无布局引擎、scoped style 不注入）：与 DataSubNav / 交易数据四 tab
// 共用同一份实现；响应式形态只能对 SFC 规则文本做断言（#852 整页形态，本仓既有范式）。
import { createMediaBlock, createStyleRuleBody } from '../../trading/__tests__/styleRuleBody'

// 导入向导（#823 / 契约 rest §2.12.2–§2.12.5）：分步、禁用品类可见说明、预览四计数、
// 取数轮询不假报成功、取消不改库、三种提交失败语义、刷新恢复在途批次。
//
// 端点模块整体 mock（#852 起组件只消费跨路由结果 store `stores/dataImport`，不再是「不碰 Pinia」）：
// 用例只断言「发了什么请求」与渲染结果。
// #852 起提交成功会 `router.push('/data')`（结果经 stores/dataImport 跨路由承载），
// 因此 vue-router 只保留 useRouter（本组件不渲染 RouterLink）；pushMock 走 vi.hoisted：
// vi.mock 的工厂在静态 import 求值时就被调用，普通顶层 const 会撞 TDZ。
const pushMock = vi.hoisted(() => vi.fn())
vi.mock('vue-router', () => ({ useRouter: () => ({ push: pushMock }) }))

vi.mock('@/api/dataProviders', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/api/dataProviders')>()
  return {
    ...actual,
    dataProvidersApi: { getProviders: vi.fn(), updateProvider: vi.fn() },
  }
})

vi.mock('@/api/dataImport', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/api/dataImport')>()
  return {
    ...actual,
    dataImportApi: {
      createBatch: vi.fn(),
      listBatches: vi.fn(),
      getBatch: vi.fn(),
      commitBatch: vi.fn(),
      cancelBatch: vi.fn(),
    },
  }
})

const PROVIDER: ProviderView = {
  id: 'gm',
  name: '掘金量化',
  status: 'configured',
  config: { token: '****', endpoint: '192.168.0.20:7001' },
  config_error: null,
  sdk_version: null,
  product_classes: ['futures', 'option', 'equity', 'fund', 'bond'],
  disabled_product_classes: [
    { id: 'index', reason: 'not imported in this release' },
    { id: 'concept', reason: 'no matching product class value' },
  ],
  exchanges: ['SHFE', 'DCE', 'CZCE', 'CFFEX', 'INE', 'GFEX', 'SSE', 'SZSE', 'BSE'],
  scopes: ['latest', 'trading_day'],
  modes: ['fill_gaps', 'overwrite'],
}

/** 向导 SFC 源码：整页形态的响应式断言用（jsdom 无布局引擎，只能读规则文本） */
const wizardSource = readFileSync(
  join(dirname(fileURLToPath(import.meta.url)), '..', 'ImportWizardCard.vue'),
  'utf8',
)
/** Modal 已 Teleport 到 body（#1119）：对话框内元素不在 wrapper 内，统一从 document.body 查 */
const bodyDom = () => new DOMWrapper(document.body)
const styleRuleBody = createStyleRuleBody(wizardSource, 'ImportWizardCard.vue')
const mediaBlock = createMediaBlock(wizardSource, 'ImportWizardCard.vue')

const PREVIEW: ImportPreview = {
  insert: 11,
  fill: 12,
  unchanged: 13,
  reject: 2,
  fill_fields: [{ column: 'contract_size', rows: 12 }],
  reject_reasons: [{ code: 'field_invalid', field: 'price_tick', rows: 2 }],
  rejects: [{ instrument_id: 'MA601', reason: 'invalid field: price_tick' }],
  market_version: 'mv-1',
  computed_at: '2026-12-13T08:00:00Z',
}

function batchHeader(overrides: Partial<ImportBatchHeader> = {}): ImportBatchHeader {
  return {
    batch_id: 7,
    provider: 'gm',
    status: 'ready',
    mode: 'fill_gaps',
    request: {
      product_classes: ['futures'],
      exchanges: ['SHFE'],
      scope: { kind: 'latest' },
    },
    created_at: '2026-12-13T08:00:00Z',
    updated_at: '2026-12-13T08:01:00Z',
    summary: null,
    failure: null,
    ...overrides,
  }
}

function readyDetail(batchId = 7, preview: ImportPreview = PREVIEW): ImportBatchDetailResponse {
  return { batch: batchHeader({ batch_id: batchId }), preview }
}

/** 等待真实定时器（轮询用真实 timers：间隔由 mock 的 poll_after_ms=1 控制，测试无需 fake timers） */
function tick(ms = 5): Promise<void> {
  return new Promise(resolve => setTimeout(resolve, ms))
}

/** 等「多级 await + 渲染」走完（组件内部 promise 链比单次 flushPromises 深一层） */
async function settle(): Promise<void> {
  await flushPromises()
  await nextTick()
}

/** 等到满足判据（轮询是异步的，断言前先等目标节点出现） */
async function waitFor(
  wrapper: VueWrapper,
  selector: string,
  attempts = 20,
): Promise<boolean> {
  for (let i = 0; i < attempts; i += 1) {
    if (wrapper.find(selector).exists()) return true
    await tick(5)
    await settle()
  }
  return wrapper.find(selector).exists()
}

async function mountWizard(): Promise<VueWrapper> {
  const wrapper = mount(ImportWizardCard)
  await settle()
  return wrapper
}

/** 等提交终态落地（轮询是异步的）：跨路由结果快照出现即视为成功 */
async function waitForCommit(
  importStore: ReturnType<typeof useDataImportStore>,
  attempts = 20,
): Promise<boolean> {
  for (let i = 0; i < attempts; i += 1) {
    if (importStore.lastCommitted !== null) return true
    await tick(5)
    await settle()
  }
  return importStore.lastCommitted !== null
}

/** 走完 1–5 步（默认：期货 + 全部交易所 + 全历史 + 补缺） */
async function completeForm(wrapper: VueWrapper): Promise<void> {
  await wrapper.get('[data-test="import-next"]').trigger('click') // 1 → 2
  await nextTick()
  await wrapper.get('[data-test="import-product-futures"]').setValue(true)
  await wrapper.get('[data-test="import-next"]').trigger('click') // 2 → 3
  await nextTick()
  await wrapper.get('[data-test="import-exchange-all"]').trigger('click')
  await wrapper.get('[data-test="import-next"]').trigger('click') // 3 → 4
  await nextTick()
  await wrapper.get('[data-test="import-scope-latest"]').setValue(true)
  await wrapper.get('[data-test="import-next"]').trigger('click') // 4 → 5
  await nextTick()
  await wrapper.get('[data-test="import-mode-fill_gaps"]').setValue(true)
  await nextTick()
}

/** 走完表单并触发取数，等到预览出现 */
async function reachPreview(wrapper: VueWrapper): Promise<void> {
  await completeForm(wrapper)
  await wrapper.get('[data-test="import-fetch"]').trigger('click')
  expect(await waitFor(wrapper, '[data-test="import-preview"]')).toBe(true)
}

describe('ImportWizardCard（#823 导入向导）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.clearAllMocks()
    pushMock.mockResolvedValue(undefined)
    vi.mocked(dataProvidersApi.getProviders).mockResolvedValue({ providers: [PROVIDER] })
    vi.mocked(dataImportApi.listBatches).mockResolvedValue({ batches: [] })
    vi.mocked(dataImportApi.createBatch).mockResolvedValue({
      batch_id: 7,
      status: 'fetching',
      created_at: '2026-12-13T08:00:00Z',
      poll_after_ms: 1,
    })
    vi.mocked(dataImportApi.getBatch).mockResolvedValue(readyDetail())
    vi.mocked(dataImportApi.commitBatch).mockResolvedValue({
      batch_id: 7,
      status: 'committed',
      summary: { insert: 11, fill: 12, unchanged: 13, reject: 2 },
      committed_at: '2026-12-13T08:05:00Z',
    })
    vi.mocked(dataImportApi.cancelBatch).mockResolvedValue({
      batch_id: 7,
      status: 'discarded',
      discarded_rows: 360,
    })
  })

  afterEach(() => {
    vi.useRealTimers()
    // 用例结束确认 Teleport 到 body 的弹窗无残留并兜底清理，避免跨用例 DOM 泄漏（#1119）
    const leaked = document.body.querySelector('[role="dialog"]')
    document.body.querySelectorAll('.modal-overlay').forEach((el) => el.remove())
    document.body.style.overflow = ''
    expect(leaked, '用例结束时 body 留有残留对话框').toBeNull()
  })

  // ---- #852 整页形态：根容器 / 左侧竖向步骤条 / 页脚导航 / 响应式三档 ----

  it('整页形态：根节点不再是卡片、左侧竖向步骤条有可访问名、页脚保留上一步/下一步', async () => {
    const wrapper = await mountWizard()

    const root = wrapper.get('[data-test="import-wizard"]')
    expect(root.element.tagName).toBe('SECTION')
    expect(root.classes()).toContain('import-wizard')
    // 整页已有唯一的 h1（页面层），向导不再自带卡片标题
    expect(root.classes()).not.toContain('ds-card')
    expect(wrapper.find('h2').exists()).toBe(false)

    // 桌面/平板：左侧竖向步骤条（nav 是地标，ol 是六个步骤）
    const rail = wrapper.get('nav[aria-label="导入向导步骤"]')
    expect(rail.findAll('li')).toHaveLength(6)
    expect(rail.get('[aria-current="step"]').text()).toContain('提供商')

    // 手机顶部进度已渲染（默认由 CSS 隐藏）：文案随步骤推进更新
    expect(wrapper.get('[data-test="import-mobile-progress"]').text()).toContain('第 1 / 6 步')

    // 页脚：第 1 步没有「上一步」，有「下一步」
    expect(wrapper.find('footer.import-wizard__footer').exists()).toBe(true)
    expect(wrapper.find('[data-test="import-next"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="import-back"]').exists()).toBe(false)

    await wrapper.get('[data-test="import-next"]').trigger('click')
    await nextTick()
    expect(wrapper.get('[data-test="import-mobile-progress"]').text()).toContain('第 2 / 6 步')
    expect(wrapper.get('nav[aria-label="导入向导步骤"] [aria-current="step"]').text())
      .toContain('品类')
    expect(wrapper.find('[data-test="import-back"]').exists()).toBe(true)
    wrapper.unmount()
  })

  it('响应式形态（规则文本断言）：桌面两栏步骤条、平板收窄、手机顶部进度 + 固定底栏', () => {
    // 桌面/平板默认：两栏（左侧步骤条固定宽 + 右侧正文可收缩）
    const layout = styleRuleBody('.import-wizard__layout')
    expect(layout).toContain('grid-template-columns')
    expect(layout).toContain('200px minmax(0, 1fr)')
    // 桌面/平板不渲染手机顶部进度（默认 display: none）
    expect(styleRuleBody('.import-wizard__mobile-head')).toContain('display: none')

    // 平板（768–1023.98）：只收窄步骤条与 gap，不隐藏步骤条
    const tablet = mediaBlock('(min-width: 768px) and (max-width: 1023.98px)')
    expect(tablet).toContain('160px minmax(0, 1fr)')
    expect(tablet).not.toContain('.import-wizard__rail')

    // 手机（错误断点写法会让这条整体失配，因此断点本身也被钉住）
    const mobile = mediaBlock('(max-width: 767.98px)')
    // 顶部进度显示、左侧步骤条隐藏（手机上不做横向步骤条）
    expect(mobile).toMatch(/\.import-wizard__mobile-head\s*\{[^}]*display:\s*block;/)
    expect(mobile).toMatch(/\.import-wizard__rail\s*\{\s*display:\s*none;/)
    // 页脚变固定底栏，且底栏不再重复「第 N / 6 步」
    expect(mobile).toMatch(/\.import-wizard__footer\s*\{[^}]*position:\s*fixed;/)
    expect(mobile).toMatch(/\.import-wizard__nav-progress\s*\{\s*display:\s*none;/)
    // 主按钮占满底栏剩余宽度（拇指可达）
    expect(mobile).toMatch(/\.import-wizard__nav-actions > \.ds-btn--primary\s*\{[^}]*flex:\s*1;/)
    // 固定底栏会盖住页面末尾内容：根容器留出底部内边距
    expect(mobile).toMatch(/\.import-wizard\s*\{[^}]*padding-bottom:/)
  })

  // ---- 第 1 / 2 / 4 步的产品边界与控件形态 ----

  it('挂载即读提供商目录并自动选中唯一提供商；已配置时「下一步」可用', async () => {
    const wrapper = await mountWizard()

    expect(vi.mocked(dataProvidersApi.getProviders)).toHaveBeenCalledTimes(1)
    expect(wrapper.find('[data-test="import-panel-provider"]').exists()).toBe(true)
    expect((wrapper.get('[data-test="import-provider-gm"]').element as HTMLInputElement).checked)
      .toBe(true)
    expect(wrapper.find('[data-test="import-provider-unconfigured"]').exists()).toBe(false)
    // 三档映射的第一档：成功色徽标「已配置」
    expect(wrapper.get('[data-test="import-provider-state-gm"]').text()).toBe('已配置')
    expect(wrapper.get('[data-test="import-provider-state-gm"]').classes())
      .toContain('ds-tag--success')
    expect((wrapper.get('[data-test="import-next"]').element as HTMLButtonElement).disabled)
      .toBe(false)
    wrapper.unmount()
  })

  it('凭据未配置：给可操作的引导（指向「数据提供商凭据」页）而不是让用户直接失败', async () => {
    vi.mocked(dataProvidersApi.getProviders).mockResolvedValue({
      providers: [{ ...PROVIDER, status: 'unconfigured', config: null }],
    })
    const wrapper = await mountWizard()

    const guidance = wrapper.get('[data-test="import-provider-unconfigured"]')
    expect(guidance.text()).toContain('数据提供商凭据')
    expect(guidance.text()).toContain('终端地址')
    expect(guidance.text()).toContain('provider_not_configured')
    // 三档映射的中间档：徽标「未配置」+ 警告色（不是二态的「非成功即失败」）
    expect(wrapper.get('[data-test="import-provider-state-gm"]').text()).toBe('未配置')
    expect(wrapper.get('[data-test="import-provider-state-gm"]').classes())
      .toContain('ds-tag--warning')
    // 不能继续：下一步禁用（服务端也会 409 兜底）
    expect((wrapper.get('[data-test="import-next"]').element as HTMLButtonElement).disabled)
      .toBe(true)
    wrapper.unmount()
  })

  it('提供商配置损坏（corrupt）：危险色徽标 + 展示服务端 config_error 原文 + 不能继续', async () => {
    const configError = '读取失败: configs/data_provider_gm.json: 第 3 行缺少 token 字段'
    vi.mocked(dataProvidersApi.getProviders).mockResolvedValue({
      providers: [{
        ...PROVIDER,
        status: 'corrupt',
        config: null,
        config_error: configError,
      }],
    })
    const wrapper = await mountWizard()

    // 徽标走三档共享映射：文案「配置损坏」+ 危险色（旧二态会把它误显成「未配置」）
    const badge = wrapper.get('[data-test="import-provider-state-gm"]')
    expect(badge.text()).toBe('配置损坏')
    expect(badge.classes()).toContain('ds-tag--danger')
    // 选项描述走 corrupt 专属分支（「配置文件无法解析」而非「凭据未配置」），
    // 与徽标断言分开钉住：徽标能过、描述分支写错时这里会红。
    const optionDesc = wrapper.get(
      '[data-test="import-panel-provider"] .import-wizard__option-desc',
    ).text()
    expect(optionDesc).toContain('配置文件无法解析')
    expect(optionDesc).not.toContain('凭据未配置')

    // 选中项告警：展示服务端保留的原因原文（不是前端猜的文案）
    const alert = wrapper.get('[data-test="import-provider-corrupt"]')
    expect(alert.classes()).toContain('ds-alert--danger')
    expect(alert.text()).toContain('提供商配置损坏')
    // 指向凭据页（页面名「数据提供商凭据」，与页头 / 路由标题一致）
    expect(alert.text()).toContain('数据提供商凭据')
    expect(alert.text()).toContain('provider_not_configured')
    expect(wrapper.get('[data-test="import-provider-corrupt-reason"]').text()).toBe(configError)

    // 未修复时不可继续（服务端 409 兜底）
    expect((wrapper.get('[data-test="import-next"]').element as HTMLButtonElement).disabled)
      .toBe(true)
    wrapper.unmount()
  })

  it('禁用品类：可见地展示服务端原因且不可选（不是静默隐藏）；只选期权时提示标的风险', async () => {
    const wrapper = await mountWizard()
    await wrapper.get('[data-test="import-next"]').trigger('click')
    await nextTick()

    // 服务端目录给出的两个禁用品类都渲染出来，原因**原样**展示（前端不硬编码说明）
    expect(wrapper.get('[data-test="import-product-disabled-index"]').text())
      .toContain('not imported in this release')
    expect(wrapper.get('[data-test="import-product-disabled-concept"]').text())
      .toContain('no matching product class value')
    expect(wrapper.findAll('[data-test="import-product-disabled-reason"]')).toHaveLength(2)
    // 禁用项没有可勾选的 input（不会发出品类请求）；证券品类已开放 → 有 input
    expect(wrapper.find('[data-test="import-product-index"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="import-product-concept"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="import-product-equity"]').exists()).toBe(true)

    // 只选期权：给出 underlying_unresolved 的级联风险提示
    await wrapper.get('[data-test="import-product-option"]').setValue(true)
    await nextTick()
    expect(wrapper.text()).toContain('underlying_unresolved')
    wrapper.unmount()
  })

  it('范围的两个形态用不同控件表达：交易日才出现日期框，且日期非法时不能继续', async () => {
    const wrapper = await mountWizard()
    await wrapper.get('[data-test="import-next"]').trigger('click')
    await nextTick()
    await wrapper.get('[data-test="import-product-futures"]').setValue(true)
    await wrapper.get('[data-test="import-next"]').trigger('click')
    await nextTick()
    await wrapper.get('[data-test="import-exchange-all"]').trigger('click')
    await wrapper.get('[data-test="import-next"]').trigger('click')
    await nextTick()

    // 两个形态是两张不同的单选卡，不是同一个输入框
    expect(wrapper.find('[data-test="import-scope-latest"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="import-scope-trading_day"]').exists()).toBe(true)
    // 选「全历史」时不出现日期框
    await wrapper.get('[data-test="import-scope-latest"]').setValue(true)
    await nextTick()
    expect(wrapper.find('[data-test="import-scope-day"]').exists()).toBe(false)
    expect((wrapper.get('[data-test="import-next"]').element as HTMLButtonElement).disabled)
      .toBe(false)

    // 选「指定交易日」才出现日期框；日期为空时不能继续
    await wrapper.get('[data-test="import-scope-trading_day"]').setValue(true)
    await nextTick()
    expect(wrapper.find('[data-test="import-scope-day"]').exists()).toBe(true)
    expect((wrapper.get('[data-test="import-next"]').element as HTMLButtonElement).disabled)
      .toBe(true)

    await wrapper.get('[data-test="import-scope-date"]').setValue('2026-12-11')
    await nextTick()
    expect((wrapper.get('[data-test="import-next"]').element as HTMLButtonElement).disabled)
      .toBe(false)
    wrapper.unmount()
  })

  // ---- 核心流程：取数进行中 → 预览 → 提交 ----

  it('创建批次按契约 body 发请求；取数期间显示进行中，轮询到预览才显示计数（不假报成功）', async () => {
    let resolveDetail: (detail: ImportBatchDetailResponse) => void = () => {}
    vi.mocked(dataImportApi.getBatch).mockImplementation(
      () => new Promise(resolve => { resolveDetail = resolve }),
    )
    const wrapper = await mountWizard()
    await completeForm(wrapper)

    await wrapper.get('[data-test="import-fetch"]').trigger('click')
    await settle()

    // 创建请求：scope 显式 latest、mode/品类/交易所来自表单选择
    expect(vi.mocked(dataImportApi.createBatch)).toHaveBeenCalledWith({
      provider: 'gm',
      product_classes: ['futures'],
      exchanges: ['SHFE', 'DCE', 'CZCE', 'CFFEX', 'INE', 'GFEX', 'SSE', 'SZSE', 'BSE'],
      scope: { kind: 'latest' },
      mode: 'fill_gaps',
    })
    // 202 只表示批次已创建：此时必须是「取数中」，不得出现预览 / 成功
    expect(wrapper.find('[data-test="import-in-progress"]').exists()).toBe(true)
    expect(wrapper.get('[data-test="import-in-progress"]').text()).toContain('正在取数')
    expect(wrapper.find('[data-test="import-preview"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="import-committed"]').exists()).toBe(false)

    // 轮询返回 ready + preview 后才进入预览
    resolveDetail(readyDetail())
    expect(await waitFor(wrapper, '[data-test="import-preview"]')).toBe(true)
    expect(wrapper.get('[data-test="import-preview-insert"]').text()).toContain('11')
    expect(wrapper.get('[data-test="import-preview-fill"]').text()).toContain('12')
    expect(wrapper.get('[data-test="import-preview-unchanged"]').text()).toContain('13')
    expect(wrapper.get('[data-test="import-preview-reject"]').text()).toContain('2')
    expect(vi.mocked(dataImportApi.getBatch)).toHaveBeenCalledWith(7)
    wrapper.unmount()
  })

  it('提交带预览的 market_version；成功后记录跨路由结果并回数据浏览页（不弹 toast、不留成功面板）', async () => {
    const wrapper = await mountWizard()
    await reachPreview(wrapper)
    const importStore = useDataImportStore()

    await wrapper.get('[data-test="import-submit"]').trigger('click')
    await settle()

    expect(vi.mocked(dataImportApi.commitBatch)).toHaveBeenCalledWith(7, {
      market_version: 'mv-1',
    })
    // 结果快照是数据浏览页常驻结果行的唯一数据源：批次 / 提供商 / 四计数全在
    expect(importStore.lastCommitted).toEqual({
      batchId: 7,
      providerName: '掘金量化',
      summary: { insert: 11, fill: 12, unchanged: 13, reject: 2 },
    })
    expect(importStore.resultText).toBe(
      '导入已完成（批次 #7，提供商 掘金量化）：新增 11 行 / 可补 12 行 / 无变化 13 行 / 拒绝 2 行。明细见消息中心通知。',
    )
    // 完成后回数据浏览页；写操作成功不弹 toast（ADR 0080 决策 4）
    expect(pushMock).toHaveBeenCalledWith('/data')
    expect(useToastStore().items).toHaveLength(0)
    // 成功面板已删除：向导不再自己展示汇总（明细在消息中心通知里）
    expect(wrapper.find('[data-test="import-committed"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="import-result-insert"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('批次带跳过统计：预览 0 行时说明跳过导致，结果快照带跳过数量与原因', async () => {
    // #857：跳过与拒绝分开；0 行批次必须能看出是跳过导致而不是提供商没有数据。
    const zeroPreview: ImportPreview = {
      insert: 0,
      fill: 0,
      unchanged: 0,
      reject: 0,
      fill_fields: [],
      reject_reasons: [],
      rejects: [],
      market_version: 'mv-1',
      computed_at: '2026-12-13T08:00:00Z',
    }
    vi.mocked(dataImportApi.getBatch).mockResolvedValue({
      batch: batchHeader({ skipped: { virtual_contract: 659 } }),
      preview: zeroPreview,
    })
    vi.mocked(dataImportApi.commitBatch).mockResolvedValue({
      batch_id: 7,
      status: 'committed',
      summary: { insert: 0, fill: 0, unchanged: 0, reject: 0 },
      committed_at: '2026-12-13T08:02:00Z',
    })
    const wrapper = await mountWizard()
    await reachPreview(wrapper)

    // 预览面板：跳过原因独立成块，0 行原因说「跳过导致」
    expect(wrapper.get('[data-test="import-preview-skipped"]').text())
      .toContain('虚拟 / 连续合约')
    expect(wrapper.get('[data-test="import-preview-zero-reason"]').text())
      .toContain('跳过导致')

    await wrapper.get('[data-test="import-submit"]').trigger('click')
    await settle()

    // 结果快照把批次头的 skipped 带到 /data 结果行（提交响应本身没有该字段）
    const importStore = useDataImportStore()
    expect(importStore.lastCommitted).toEqual({
      batchId: 7,
      providerName: '掘金量化',
      summary: { insert: 0, fill: 0, unchanged: 0, reject: 0 },
      skipped: { virtual_contract: 659 },
    })
    expect(importStore.resultText).toContain('跳过 659 行（虚拟 / 连续合约 659 行）')
    expect(importStore.resultText).toContain('跳过导致，不是提供商没有数据')
    wrapper.unmount()
  })

  it('提交成功但响应不带 summary：不编造零计数，仍回数据浏览页', async () => {
    const wrapper = await mountWizard()
    await reachPreview(wrapper)
    const importStore = useDataImportStore()
    vi.mocked(dataImportApi.commitBatch).mockResolvedValue({
      batch_id: 7,
      status: 'committed',
      summary: null,
      committed_at: null,
    })

    await wrapper.get('[data-test="import-submit"]').trigger('click')
    await settle()

    // 服务端没回读计数时，结果行宁可不出现也不能伪造「新增 0 行」
    expect(importStore.lastCommitted).toBeNull()
    expect(importStore.resultText).toBe('')
    // 但「已提交」这个事实仍要把用户送回数据浏览页（明细在消息中心通知里）
    expect(pushMock).toHaveBeenCalledWith('/data')
    expect(useToastStore().items).toHaveLength(0)
    wrapper.unmount()
  })

  // ---- 取消：文案与行为都承诺「不改库」 ----

  it('取消对话框明确写清「不会改动数据库」，确认后只调 cancel 并显示库未改动', async () => {
    const wrapper = await mountWizard()
    await reachPreview(wrapper)

    await wrapper.get('[data-test="import-cancel-open"]').trigger('click')
    await settle()

    const dialog = bodyDom().get('[data-test="import-cancel-dialog"]')
    expect(dialog.text()).toContain('不会改动数据库')
    expect(dialog.text()).toContain('合约表一行都不会变')
    expect(dialog.text()).toContain('新增 11 行')
    // 确认之前不发取消请求（用户还可反悔）
    expect(vi.mocked(dataImportApi.cancelBatch)).not.toHaveBeenCalled()

    await bodyDom().get('[data-test="import-cancel-confirm"]').trigger('click')
    await settle()

    expect(vi.mocked(dataImportApi.cancelBatch)).toHaveBeenCalledWith(7)
    const cancelled = wrapper.get('[data-test="import-cancelled"]')
    expect(cancelled.text()).toContain('数据库保持原样')
    expect(wrapper.get('[data-test="import-cancelled-text"]').text())
      .toContain('合约表一行都没有改动')
    expect(wrapper.get('[data-test="import-cancelled-text"]').text()).toContain('360')
    wrapper.unmount()
  })

  // ---- 提交的三类失败语义 ----

  it('409 preview_stale：重新拉预览并提示再次确认，绝不自动重试提交', async () => {
    const wrapper = await mountWizard()
    await reachPreview(wrapper)
    const refreshedPreview: ImportPreview = { ...PREVIEW, unchanged: 999, market_version: 'mv-2' }
    vi.mocked(dataImportApi.getBatch).mockResolvedValue(readyDetail(7, refreshedPreview))
    vi.mocked(dataImportApi.commitBatch).mockRejectedValue(new ApiError(409, {
      error: 'preview is stale, re-preview required',
      code: 'preview_stale',
    }))

    await wrapper.get('[data-test="import-submit"]').trigger('click')
    await settle()

    // 只提交一次（不自动重试）；恢复路径是重新 GET 详情拿新 market_version
    expect(vi.mocked(dataImportApi.commitBatch)).toHaveBeenCalledTimes(1)
    expect(vi.mocked(dataImportApi.getBatch)).toHaveBeenCalledWith(7)
    expect(wrapper.get('[data-test="import-error"]').text()).toContain('预览已过期')
    expect(wrapper.get('[data-test="import-error"]').text()).toContain('不会自动重试')
    // 新预览已回填（数字变化证明是重新算过的预览）
    expect(wrapper.get('[data-test="import-preview-unchanged"]').text()).toContain('999')
    expect(wrapper.find('[data-test="import-committed"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('504 commit_unconfirmed：显示「结果未确认」而不是成功；核对为已提交后才记录结果', async () => {
    const wrapper = await mountWizard()
    await reachPreview(wrapper)
    const importStore = useDataImportStore()
    vi.mocked(dataImportApi.commitBatch).mockRejectedValue(new ApiError(504, {
      error: 'commit result unconfirmed',
      code: 'commit_unconfirmed',
    }))
    vi.mocked(dataImportApi.getBatch)
      .mockResolvedValueOnce({ batch: batchHeader({ status: 'committing' }) })
      .mockResolvedValue({
        batch: batchHeader({
          status: 'committed',
          summary: { insert: 11, fill: 12, unchanged: 13, reject: 2 },
        }),
      })

    await wrapper.get('[data-test="import-submit"]').trigger('click')
    await settle()

    const unconfirmed = wrapper.get('[data-test="import-unconfirmed"]')
    expect(unconfirmed.text()).toContain('提交结果未确认')
    expect(unconfirmed.text()).toContain('不能视为已提交')
    expect(unconfirmed.text()).toContain('不会自动重试')
    expect(wrapper.find('[data-test="import-committed"]').exists()).toBe(false)

    // 核对读取到 committed 后才记录结果并回数据浏览页（之前任何一步都没假报）
    expect(await waitForCommit(importStore)).toBe(true)
    expect(importStore.lastCommitted).toEqual({
      batchId: 7,
      providerName: '掘金量化',
      summary: { insert: 11, fill: 12, unchanged: 13, reject: 2 },
    })
    expect(pushMock).toHaveBeenCalledWith('/data')
    expect(wrapper.find('[data-test="import-committed"]').exists()).toBe(false)
    // 核对结论仍以常驻行内文本留档（导航失败 / 组件未卸载时可见）
    expect(wrapper.text()).toContain('核对为成功')
    wrapper.unmount()
  })

  it('创建时 409 provider_not_configured：给凭据引导文案，停在模式步骤不崩溃', async () => {
    vi.mocked(dataImportApi.createBatch).mockRejectedValue(new ApiError(409, {
      error: 'provider not configured',
      code: 'provider_not_configured',
    }))
    const wrapper = await mountWizard()
    await completeForm(wrapper)

    await wrapper.get('[data-test="import-fetch"]').trigger('click')
    await settle()

    expect(wrapper.get('[data-test="import-error"]').text()).toContain('凭据')
    expect(wrapper.get('[data-test="import-error"]').text()).toContain('数据提供商凭据')
    // 仍在第 5 步（可改参数 / 去配置后重试），没有进入轮询
    expect(wrapper.find('[data-test="import-fetch"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="import-in-progress"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('创建请求超时（结果未知）：提示先核对在途批次，并提供「检查在途批次」入口', async () => {
    vi.mocked(dataImportApi.createBatch).mockRejectedValue(new ApiTimeoutError(10_000))
    const wrapper = await mountWizard()
    await completeForm(wrapper)

    await wrapper.get('[data-test="import-fetch"]').trigger('click')
    await settle()

    expect(wrapper.get('[data-test="import-error"]').text()).toContain('无法确认批次是否已创建')
    expect(wrapper.find('[data-test="import-recheck"]').exists()).toBe(true)
    // 不提示重试创建（避免重复批次），而是核对在途批次
    await wrapper.get('[data-test="import-recheck"]').trigger('click')
    await settle()
    expect(vi.mocked(dataImportApi.listBatches)).toHaveBeenCalledTimes(2)
    expect(wrapper.get('[data-test="import-notice"]').text()).toContain('没有正在进行的导入批次')
    wrapper.unmount()
  })

  // ---- 刷新后恢复在途批次 ----

  it('刷新后恢复就绪批次：直接进入预览步并提示已恢复（不必重新取数）', async () => {
    vi.mocked(dataImportApi.listBatches).mockResolvedValue({
      batches: [{
        batch_id: 9,
        provider: 'gm',
        status: 'ready',
        mode: 'fill_gaps',
        created_at: '',
        updated_at: '',
      }],
    })
    vi.mocked(dataImportApi.getBatch).mockResolvedValue(readyDetail(9))

    const wrapper = await mountWizard()

    expect(await waitFor(wrapper, '[data-test="import-preview"]')).toBe(true)
    expect(wrapper.get('[data-test="import-notice"]').text()).toContain('已恢复批次 #9')
    expect(vi.mocked(dataImportApi.createBatch)).not.toHaveBeenCalled()
    // 恢复的批次提交时用的是它自己的 market_version
    await wrapper.get('[data-test="import-submit"]').trigger('click')
    await settle()
    expect(vi.mocked(dataImportApi.commitBatch)).toHaveBeenCalledWith(9, {
      market_version: 'mv-1',
    })
    wrapper.unmount()
  })

  it('AC6：在途批次离开页面（卸载）不取消，重新进入可继续操作同一批次', async () => {
    // 第一次进入：创建批次后轮询挂住，停在「取数中」
    vi.mocked(dataImportApi.getBatch).mockImplementation(
      () => new Promise(() => {}),
    )
    const first = await mountWizard()
    await completeForm(first)
    await first.get('[data-test="import-fetch"]').trigger('click')
    await settle()
    expect(first.find('[data-test="import-in-progress"]').exists()).toBe(true)

    // 离开路由（组件卸载）：不发取消请求，在途批次留在服务端继续跑
    first.unmount()
    expect(vi.mocked(dataImportApi.cancelBatch)).not.toHaveBeenCalled()

    // 重新进入：列表里还有该在途批次 → 提示已恢复，轮询到 ready 后可继续预览 / 提交
    vi.mocked(dataImportApi.listBatches).mockResolvedValue({
      batches: [{
        batch_id: 12,
        provider: 'gm',
        status: 'fetching',
        mode: 'fill_gaps',
        created_at: '',
        updated_at: '',
      }],
    })
    vi.mocked(dataImportApi.getBatch).mockResolvedValue(readyDetail(12))
    const reopened = await mountWizard()

    expect(await waitFor(reopened, '[data-test="import-preview"]')).toBe(true)
    expect(reopened.get('[data-test="import-notice"]').text()).toContain('已恢复批次 #12')
    // 可继续操作同一批次：提交带的还是它自己的 market_version
    await reopened.get('[data-test="import-submit"]').trigger('click')
    await settle()
    expect(vi.mocked(dataImportApi.commitBatch)).toHaveBeenCalledWith(12, {
      market_version: 'mv-1',
    })
    reopened.unmount()
  })

  it('终态批次不自动恢复（避免每次进页都看到旧结果）', async () => {
    vi.mocked(dataImportApi.listBatches).mockResolvedValue({
      batches: [{
        batch_id: 5,
        provider: 'gm',
        status: 'committed',
        mode: 'fill_gaps',
        created_at: '',
        updated_at: '',
      }],
    })

    const wrapper = await mountWizard()

    expect(wrapper.find('[data-test="import-panel-provider"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="import-preview"]').exists()).toBe(false)
    expect(vi.mocked(dataImportApi.getBatch)).not.toHaveBeenCalled()
    wrapper.unmount()
  })

  // ---- 目录读取失败 ----

  it('提供商目录读取失败：行内错误 + 重试（GET 幂等）', async () => {
    vi.mocked(dataProvidersApi.getProviders)
      .mockRejectedValueOnce(new ApiError(500, { error: 'boom' }))
      .mockResolvedValue({ providers: [PROVIDER] })

    const wrapper = await mountWizard()

    expect(wrapper.get('[data-test="import-wizard-load-error"]').text()).toContain('读取失败')
    await wrapper.get('[data-test="import-wizard-retry"]').trigger('click')
    await settle()
    expect(wrapper.find('[data-test="import-panel-provider"]').exists()).toBe(true)
    wrapper.unmount()
  })

  // ---- 提交在途 / batch_busy 的状态呈现（契约 §2.12.4：不假报成功、按服务端间隔轮询） ----

  it('提交请求在途显示「提交中」：不会因提交前的 ready 旧状态误显「取数中」', async () => {
    const wrapper = await mountWizard()
    await reachPreview(wrapper)
    const importStore = useDataImportStore()
    let resolveCommit: (value: CommitImportBatchResponse) => void = () => {}
    vi.mocked(dataImportApi.commitBatch).mockImplementation(
      () => new Promise(resolve => { resolveCommit = resolve }),
    )

    await wrapper.get('[data-test="import-submit"]').trigger('click')
    await settle()

    const panel = wrapper.get('[data-test="import-in-progress"]')
    expect(panel.text()).toContain('正在提交')
    expect(panel.text()).not.toContain('正在取数')
    // 未拿到确定结果前不得显示成功
    expect(wrapper.find('[data-test="import-committed"]').exists()).toBe(false)

    resolveCommit({
      batch_id: 7,
      status: 'committed',
      summary: { insert: 11, fill: 12, unchanged: 13, reject: 2 },
      committed_at: null,
    })
    await settle()
    // 拿到确定结果后才记录跨路由结果并回数据浏览页（不再显示成功面板）
    expect(importStore.lastCommitted?.batchId).toBe(7)
    expect(importStore.lastCommitted?.summary).toEqual({
      insert: 11,
      fill: 12,
      unchanged: 13,
      reject: 2,
    })
    expect(pushMock).toHaveBeenCalledWith('/data')
    wrapper.unmount()
  })

  it('409 batch_busy：消费错误体里的真实状态与轮询间隔，按服务端节奏拿到终态', async () => {
    const wrapper = await mountWizard()
    await reachPreview(wrapper)
    const importStore = useDataImportStore()
    vi.mocked(dataImportApi.commitBatch).mockRejectedValue(new ApiError(409, {
      error: 'batch is being processed',
      code: 'batch_busy',
      status: 'committing',
      poll_after_ms: 1,
    }))
    // 轮询先挂住：等面板断言完再放行，避免「轮询已拿到终态」把进行中面板冲掉
    let resolveDetail: (detail: ImportBatchDetailResponse) => void = () => {}
    vi.mocked(dataImportApi.getBatch).mockImplementation(
      () => new Promise(resolve => { resolveDetail = resolve }),
    )

    await wrapper.get('[data-test="import-submit"]').trigger('click')
    await settle()

    // 用错误体里的 committing 而不是提交前的 ready 判断面板（否则会显示「取数中」）
    const panel = wrapper.get('[data-test="import-in-progress"]')
    expect(panel.text()).toContain('正在提交')
    expect(panel.text()).not.toContain('正在取数')
    // busy 的说明走常驻 notice：按服务端间隔轮询，不连续重发写请求
    expect(wrapper.text()).toContain('正在按服务端给出的间隔轮询')

    // 让 poll_after_ms 触发轮询（拿到待 resolve 的句柄），再放行到 committed：
    // 只有拿到终态后才记录结果并离开
    await tick(10)
    await settle()
    resolveDetail({
      batch: batchHeader({
        status: 'committed',
        summary: { insert: 11, fill: 12, unchanged: 13, reject: 2 },
      }),
    })
    expect(await waitForCommit(importStore)).toBe(true)
    expect(importStore.lastCommitted?.batchId).toBe(7)
    expect(pushMock).toHaveBeenCalledWith('/data')
    wrapper.unmount()
  })

  // ---- 失败面板：分类建议 + 可重试性 + 凭据指引 ----

  it('批次失败：分类建议可见；凭据类失败指引凭据页并可调整选择后重试', async () => {
    vi.mocked(dataImportApi.getBatch).mockResolvedValue({
      batch: batchHeader({ status: 'failed', failure: { code: 'invalid_credentials' } }),
    })
    const wrapper = await mountWizard()
    await completeForm(wrapper)

    await wrapper.get('[data-test="import-fetch"]').trigger('click')
    expect(await waitFor(wrapper, '[data-test="import-failed"]')).toBe(true)

    expect(wrapper.get('[data-test="import-failed-title"]').text()).toContain('凭据无效')
    expect(wrapper.get('[data-test="import-failed-code"]').text()).toBe('invalid_credentials')
    expect(wrapper.get('[data-test="import-failed-reconfigure"]').text())
      .toContain('数据提供商凭据')
    expect(wrapper.find('[data-test="import-adjust"]').exists()).toBe(true)

    await wrapper.get('[data-test="import-adjust"]').trigger('click')
    await settle()
    expect(wrapper.find('[data-test="import-panel-provider"]').exists()).toBe(true)
    wrapper.unmount()
  })

  it('无数据权限这类失败不提供重试入口（重试没有意义，只给原因与重新开始）', async () => {
    vi.mocked(dataImportApi.getBatch).mockResolvedValue({
      batch: batchHeader({ status: 'failed', failure: { code: 'no_data_permission' } }),
    })
    const wrapper = await mountWizard()
    await completeForm(wrapper)

    await wrapper.get('[data-test="import-fetch"]').trigger('click')
    expect(await waitFor(wrapper, '[data-test="import-failed"]')).toBe(true)

    expect(wrapper.get('[data-test="import-failed-title"]').text()).toContain('权限')
    expect(wrapper.find('[data-test="import-failed-no-retry"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="import-adjust"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="import-failed-reconfigure"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="import-restart"]').exists()).toBe(true)
    wrapper.unmount()
  })

  // ---- 轮询失败与手动刷新 ----

  it('轮询失败给行内错误；手动刷新可恢复（不会卡死也不会假成功）', async () => {
    let attempts = 0
    let release = false
    vi.mocked(dataImportApi.getBatch).mockImplementation(() => {
      attempts += 1
      if (attempts === 1) {
        return Promise.reject(new ApiError(503, {
          error: 'staging unavailable',
          code: 'staging_unavailable',
        }))
      }
      if (release) return Promise.resolve(readyDetail())
      return new Promise(() => {}) // 第 2 次轮询挂住：留给手动刷新来推进
    })
    const wrapper = await mountWizard()
    await completeForm(wrapper)

    await wrapper.get('[data-test="import-fetch"]').trigger('click')
    await tick(10)
    await settle()
    const panel = wrapper.get('[data-test="import-in-progress"]')
    expect(panel.text()).toContain('查询批次状态失败')
    expect(panel.text()).toContain('自动重试')

    release = true
    await wrapper.get('[data-test="import-poll-now"]').trigger('click')
    expect(await waitFor(wrapper, '[data-test="import-preview"]')).toBe(true)
    wrapper.unmount()
  })

  // ---- 取消失败：对话框内给出原因，不误报「已取消」 ----

  it('取消失败（批次已提交）在对话框内显示原因，不进入已取消面板', async () => {
    const wrapper = await mountWizard()
    await reachPreview(wrapper)
    vi.mocked(dataImportApi.cancelBatch).mockRejectedValue(new ApiError(400, {
      error: 'invalid batch state',
      code: 'invalid_batch_state',
    }))

    await wrapper.get('[data-test="import-cancel-open"]').trigger('click')
    await settle()
    await bodyDom().get('[data-test="import-cancel-confirm"]').trigger('click')
    await settle()

    expect(vi.mocked(dataImportApi.cancelBatch)).toHaveBeenCalledTimes(1)
    const dialog = bodyDom().get('[data-test="import-cancel-dialog"]')
    expect(dialog.text()).toContain('不能取消')
    expect(wrapper.find('[data-test="import-cancelled"]').exists()).toBe(false)
    wrapper.unmount()
  })

  // ---- #1235：断线重连后的数据面恢复（ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条） ----

  it('mount 后 runDataRecovery 重拉提供商目录并更新界面（#1235）', async () => {
    const wrapper = await mountWizard()
    expect(dataProvidersApi.getProviders).toHaveBeenCalledTimes(1)

    const other: ProviderView = { ...PROVIDER, id: 'gm2', name: '新提供商' }
    vi.mocked(dataProvidersApi.getProviders).mockResolvedValue({ providers: [other] })
    await runDataRecovery()
    await settle()

    expect(dataProvidersApi.getProviders).toHaveBeenCalledTimes(2)
    expect(wrapper.text()).toContain('新提供商')
    wrapper.unmount()
  })

  it('提供商目录读取失败（providersError）后重连恢复并清除错误（#1235）', async () => {
    vi.mocked(dataProvidersApi.getProviders).mockRejectedValueOnce(
      new ApiError(500, { error: 'boom' }),
    )
    const wrapper = await mountWizard()
    expect(wrapper.find('[data-test="import-wizard-load-error"]').exists()).toBe(true)
    expect(dataProvidersApi.getProviders).toHaveBeenCalledTimes(1)

    vi.mocked(dataProvidersApi.getProviders).mockResolvedValue({ providers: [PROVIDER] })
    await runDataRecovery()
    await settle()

    expect(dataProvidersApi.getProviders).toHaveBeenCalledTimes(2)
    expect(wrapper.find('[data-test="import-wizard-load-error"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="import-panel-provider"]').exists()).toBe(true)
    wrapper.unmount()
  })

  it('轮询连续失败停止后重连触发 getBatch 并清除 pollError（健康时不额外查批次）（#1235）', async () => {
    let attempts = 0
    vi.mocked(dataImportApi.getBatch).mockImplementation(() => {
      attempts += 1
      if (attempts <= 5) {
        return Promise.reject(new ApiError(503, {
          error: 'staging unavailable',
          code: 'staging_unavailable',
        }))
      }
      return Promise.resolve(readyDetail())
    })
    const wrapper = await mountWizard()
    await completeForm(wrapper)
    await wrapper.get('[data-test="import-fetch"]').trigger('click')
    for (let i = 0; i < 30; i += 1) {
      await tick(5)
      await settle()
      if (wrapper.text().includes('已停止自动刷新')) break
    }
    expect(wrapper.text()).toContain('已停止自动刷新')
    expect(attempts).toBe(5)

    await runDataRecovery()
    await tick(5)
    await settle()

    expect(attempts).toBe(6)
    expect(wrapper.find('[data-test="import-preview"]').exists()).toBe(true)
    expect(wrapper.text()).not.toContain('查询批次状态失败')

    // 预览就绪（pollError 已清）后再次重连：只重拉目录，不多发 getBatch
    await runDataRecovery()
    await settle()
    expect(attempts).toBe(6)
    expect(dataProvidersApi.getProviders).toHaveBeenCalledTimes(3)
    wrapper.unmount()
  })

  it('卸载后 runDataRecovery 不再请求提供商目录或批次（#1235）', async () => {
    const wrapper = await mountWizard()
    expect(dataProvidersApi.getProviders).toHaveBeenCalledTimes(1)
    wrapper.unmount()
    vi.mocked(dataProvidersApi.getProviders).mockClear()
    vi.mocked(dataImportApi.getBatch).mockClear()

    await runDataRecovery()
    await tick(5)

    expect(dataProvidersApi.getProviders).not.toHaveBeenCalled()
    expect(dataImportApi.getBatch).not.toHaveBeenCalled()
  })

  it('已挂载重连静默刷新目录：不切加载态/不卸载在途面板，失败保留现有目录与面板（#1235）', async () => {
    const wrapper = await mountWizard()
    await reachPreview(wrapper)
    expect(wrapper.find('[data-test="import-preview"]').exists()).toBe(true)

    let resolveProviders!: (value: { providers: ProviderView[] }) => void
    const pending = new Promise<{ providers: ProviderView[] }>(resolve => {
      resolveProviders = resolve
    })
    vi.mocked(dataProvidersApi.getProviders).mockImplementationOnce(() => pending)
    const recovery = runDataRecovery()
    await nextTick()
    expect(wrapper.find('[data-test="import-wizard-loading"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="import-preview"]').exists()).toBe(true)
    resolveProviders({ providers: [PROVIDER] })
    await recovery
    await settle()
    expect(wrapper.find('[data-test="import-preview"]').exists()).toBe(true)

    vi.mocked(dataProvidersApi.getProviders).mockRejectedValueOnce(new Error('network'))
    await runDataRecovery()
    await settle()
    expect(wrapper.find('[data-test="import-wizard-load-error"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="import-wizard-loading"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="import-preview"]').exists()).toBe(true)
    wrapper.unmount()
  })
})
