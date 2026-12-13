import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { nextTick } from 'vue'
import { mount, flushPromises } from '@vue/test-utils'
import type { VueWrapper } from '@vue/test-utils'
import ImportWizardCard from '../ImportWizardCard.vue'
import { dataImportApi } from '@/api/dataImport'
import { dataProvidersApi } from '@/api/dataProviders'
import { ApiError, ApiTimeoutError } from '@/api/client'
import type { ProviderView } from '@/types/dataProvider'
import type {
  CommitImportBatchResponse,
  ImportBatchDetailResponse,
  ImportBatchHeader,
  ImportPreview,
} from '@/types/dataImport'

// 导入向导（#823 / 契约 rest §2.12.2–§2.12.5）：分步、禁用品类可见说明、预览四计数、
// 取数轮询不假报成功、取消不改库、三种提交失败语义、刷新恢复在途批次。
//
// 端点模块整体 mock（组件自包含、不碰 Pinia）：用例只断言「发了什么请求」与渲染结果。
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
  product_classes: ['futures', 'option'],
  disabled_product_classes: [
    { id: 'equity', reason: 'no contract semantics fields' },
    { id: 'fund', reason: 'no contract semantics fields' },
    { id: 'bond', reason: 'no contract semantics fields' },
  ],
  exchanges: ['SHFE', 'DCE', 'CZCE', 'CFFEX', 'INE', 'GFEX'],
  scopes: ['latest', 'trading_day'],
  modes: ['fill_gaps', 'overwrite'],
}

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
    vi.clearAllMocks()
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
  })

  // ---- 第 1 / 2 / 4 步的产品边界与控件形态 ----

  it('挂载即读提供商目录并自动选中唯一提供商；已配置时「下一步」可用', async () => {
    const wrapper = await mountWizard()

    expect(vi.mocked(dataProvidersApi.getProviders)).toHaveBeenCalledTimes(1)
    expect(wrapper.find('[data-test="import-panel-provider"]').exists()).toBe(true)
    expect((wrapper.get('[data-test="import-provider-gm"]').element as HTMLInputElement).checked)
      .toBe(true)
    expect(wrapper.find('[data-test="import-provider-unconfigured"]').exists()).toBe(false)
    expect((wrapper.get('[data-test="import-next"]').element as HTMLButtonElement).disabled)
      .toBe(false)
    wrapper.unmount()
  })

  it('凭据未配置：给可操作的引导（指向凭据区块）而不是让用户直接失败', async () => {
    vi.mocked(dataProvidersApi.getProviders).mockResolvedValue({
      providers: [{ ...PROVIDER, status: 'unconfigured', config: null }],
    })
    const wrapper = await mountWizard()

    const guidance = wrapper.get('[data-test="import-provider-unconfigured"]')
    expect(guidance.text()).toContain('数据提供商凭据')
    expect(guidance.text()).toContain('终端地址')
    expect(guidance.text()).toContain('provider_not_configured')
    // 不能继续：下一步禁用（服务端也会 409 兜底）
    expect((wrapper.get('[data-test="import-next"]').element as HTMLButtonElement).disabled)
      .toBe(true)
    wrapper.unmount()
  })

  it('禁用品类：可见地说明原因且不可选（不是静默隐藏）；只选期权时提示标的风险', async () => {
    const wrapper = await mountWizard()
    await wrapper.get('[data-test="import-next"]').trigger('click')
    await nextTick()

    // 股票 / 基金 / 债券三个禁用品类都渲染出来，原因文本可见
    expect(wrapper.get('[data-test="import-product-disabled-equity"]').text())
      .toContain('合约语义字段')
    expect(wrapper.get('[data-test="import-product-disabled-equity"]').text())
      .toContain('污染字典')
    expect(wrapper.findAll('[data-test="import-product-disabled-reason"]')).toHaveLength(3)
    // 禁用项没有可勾选的 input（不会发出品类请求）
    expect(wrapper.find('[data-test="import-product-equity"]').exists()).toBe(false)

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
      exchanges: ['SHFE', 'DCE', 'CZCE', 'CFFEX', 'INE', 'GFEX'],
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

  it('提交带预览的 market_version；成功后显示汇总并要求去消息中心回看（不弹 toast 语义）', async () => {
    const wrapper = await mountWizard()
    await reachPreview(wrapper)

    await wrapper.get('[data-test="import-submit"]').trigger('click')
    await settle()

    expect(vi.mocked(dataImportApi.commitBatch)).toHaveBeenCalledWith(7, {
      market_version: 'mv-1',
    })
    const committed = wrapper.get('[data-test="import-committed"]')
    expect(committed.text()).toContain('已提交')
    expect(committed.text()).toContain('消息中心')
    expect(wrapper.get('[data-test="import-result-insert"]').text()).toContain('11')
    expect(wrapper.get('[data-test="import-result-reject"]').text()).toContain('2')

    // 「再导入一次」回到第 1 步（保留提供商选择、清空品类/交易所等本次选择）
    await wrapper.get('[data-test="import-restart"]').trigger('click')
    await settle()
    expect(wrapper.find('[data-test="import-panel-provider"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="import-committed"]').exists()).toBe(false)
    wrapper.unmount()
  })

  // ---- 取消：文案与行为都承诺「不改库」 ----

  it('取消对话框明确写清「不会改动数据库」，确认后只调 cancel 并显示库未改动', async () => {
    const wrapper = await mountWizard()
    await reachPreview(wrapper)

    await wrapper.get('[data-test="import-cancel-open"]').trigger('click')
    await settle()

    const dialog = wrapper.get('[data-test="import-cancel-dialog"]')
    expect(dialog.text()).toContain('不会改动数据库')
    expect(dialog.text()).toContain('合约表一行都不会变')
    expect(dialog.text()).toContain('新增 11 行')
    // 确认之前不发取消请求（用户还可反悔）
    expect(vi.mocked(dataImportApi.cancelBatch)).not.toHaveBeenCalled()

    await wrapper.get('[data-test="import-cancel-confirm"]').trigger('click')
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

  it('504 commit_unconfirmed：显示「结果未确认」而不是成功；核对为已提交后才显示成功', async () => {
    const wrapper = await mountWizard()
    await reachPreview(wrapper)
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

    // 核对读取到 committed 后才显示成功（之前任何一步都没假报）
    expect(await waitFor(wrapper, '[data-test="import-committed"]')).toBe(true)
    expect(wrapper.get('[data-test="import-committed"]').text()).toContain('已提交')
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
    expect(wrapper.find('[data-test="import-committed"]').exists()).toBe(true)
    wrapper.unmount()
  })

  it('409 batch_busy：消费错误体里的真实状态与轮询间隔，按服务端节奏拿到终态', async () => {
    const wrapper = await mountWizard()
    await reachPreview(wrapper)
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
    // 只有拿到终态后才显示成功
    await tick(10)
    await settle()
    resolveDetail({
      batch: batchHeader({
        status: 'committed',
        summary: { insert: 11, fill: 12, unchanged: 13, reject: 2 },
      }),
    })
    expect(await waitFor(wrapper, '[data-test="import-committed"]')).toBe(true)
    wrapper.unmount()
  })

  // ---- 失败面板：分类建议 + 可重试性 + 凭据指引 ----

  it('批次失败：分类建议可见；凭据类失败指引凭据区块并可调整选择后重试', async () => {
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
    await wrapper.get('[data-test="import-cancel-confirm"]').trigger('click')
    await settle()

    expect(vi.mocked(dataImportApi.cancelBatch)).toHaveBeenCalledTimes(1)
    const dialog = wrapper.get('[data-test="import-cancel-dialog"]')
    expect(dialog.text()).toContain('不能取消')
    expect(wrapper.find('[data-test="import-cancelled"]').exists()).toBe(false)
    wrapper.unmount()
  })
})
