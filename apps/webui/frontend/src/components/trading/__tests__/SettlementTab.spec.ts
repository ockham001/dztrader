import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import SettlementTab from '../SettlementTab.vue'
import { tdApi } from '@/api/td'
import type { TdHistoryAccountEntry, TdSettlementStatement } from '@/api/td'
import { installClipboardStub, restoreClipboard } from '@/test-utils/clipboard'
import { installDownloadStub, readCsvBlob } from './exportTestHelpers'
import type { DownloadStub } from './exportTestHelpers'
import { useToastStore } from '@/stores/toast'

// #739：结算单 tab 是**纯文本三态**组件——命中（200 text/plain 原文）/ 无记录（404）/
// 降级（200 JSON available:false）。接口函数的 HTTP 语义由 `api/td.ts` 收敛成判别联合，
// 组件测试只 mock 该联合，不重复覆盖 HTTP 解析（那是 api 层的责任）。
vi.mock('@/api/td', () => ({
  tdApi: { getSettlementStatement: vi.fn() },
}))

/** 选中交易日（历史直查作用域） */
const DATE = '20261009'
/** 结算单原文：含缩进、空行与全角字符，断言逐字保留（前端不做任何解析/格式化） */
const STATEMENT = '交易结算单\n账户：acc_a\n\n  期初权益：1,000,000.00\n  平仓盈亏：-2,500.50\n'

function meta(overrides: Partial<TdHistoryAccountEntry> = {}): TdHistoryAccountEntry {
  return { account_id: 'acc_a', account_name: '', deleted: false, ...overrides }
}

/** 页面下发的最小 props（与 TradingDataView 实际传入同形，#737/#739） */
function props(overrides: Record<string, unknown> = {}) {
  return {
    date: DATE,
    accountOptions: ['acc_a', 'acc_b'],
    accountMeta: [meta(), meta({ account_id: 'acc_b', account_name: '乙账户' })],
    today: DATE,
    ...overrides,
  }
}

describe('SettlementTab 结算单直查与复制（#739，契约 rest §2.9.17）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
  })
  afterEach(() => {
    restoreClipboard()
    vi.useRealTimers()
  })

  it('命中：按默认账户（accountOptions[0]）+ 交易日请求，原文逐字渲染进等宽 <pre>', async () => {
    vi.mocked(tdApi.getSettlementStatement).mockResolvedValue({
      kind: 'available',
      content: STATEMENT,
    })
    const wrapper = mount(SettlementTab, { props: props() })
    await flushPromises()

    // 请求入参：单账户 + 页面级交易日（契约 §2.9.17 两个查询参数都在）
    expect(tdApi.getSettlementStatement).toHaveBeenCalledWith({
      accountId: 'acc_a',
      date: DATE,
    })
    // #848：区块内不再重复显示「交易日 YYYY-MM-DD」——交易日由页面顶部选择器兼作显示
    // （与委托 / 成交 / 持仓 / 资金四个 tab 同一惯例）；断言改为文本不存在。
    expect(wrapper.text()).not.toContain('交易日 2026-10-09')
    expect(wrapper.find('.td-settlement__meta').exists()).toBe(false)

    const content = wrapper.find('[data-test="td-settlement-content"]')
    expect(content.exists()).toBe(true)
    // 等宽块 + 保留换行/空白（.ds-code 自带 white-space: pre + overflow: auto）
    expect(content.element.tagName).toBe('PRE')
    expect(content.classes()).toContain('ds-code')
    expect(content.element.textContent).toBe(STATEMENT)
    // 命中不是空态：两者不得同时出现
    expect(wrapper.find('[data-test="td-settlement-empty"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('账户下拉：label 程序化关联、选项展示名取 accountMeta 并回落 account_id、默认选中第一个', async () => {
    vi.mocked(tdApi.getSettlementStatement).mockResolvedValue({
      kind: 'available',
      content: STATEMENT,
    })
    const wrapper = mount(SettlementTab, { props: props() })
    await flushPromises()

    // label for + select id 是唯一程序化关联（不靠视觉位置）
    expect(wrapper.find('label[for="td-settlement-account"]').exists()).toBe(true)
    const select = wrapper.find('[data-test="td-settlement-account"]')
    expect(select.element.tagName).toBe('SELECT')
    expect(select.attributes('id')).toBe('td-settlement-account')
    // 展示名：acc_a 的 account_name 为空 → 回落 account_id；acc_b 用 account_name
    expect(select.findAll('option').map(option => option.text())).toEqual(['acc_a', '乙账户'])
    expect((select.element as HTMLSelectElement).value).toBe('acc_a')
    wrapper.unmount()
  })

  it('复制成功：剪贴板写入原文，不弹 toast（成功回执不构成系统状态）', async () => {
    vi.mocked(tdApi.getSettlementStatement).mockResolvedValue({
      kind: 'available',
      content: STATEMENT,
    })
    const writeText = vi.fn().mockResolvedValue(undefined)
    installClipboardStub({ writeText })
    const wrapper = mount(SettlementTab, { props: props() })
    await flushPromises()

    const copy = wrapper.find('[data-test="td-settlement-copy"]')
    expect(copy.attributes('disabled')).toBeUndefined()
    await copy.trigger('click')
    await flushPromises()

    expect(writeText).toHaveBeenCalledTimes(1)
    expect(writeText).toHaveBeenCalledWith(STATEMENT)
    // 成功不弹 toast（ADR 0080 决策 4：纯操作回执）；失败才可见
    expect(useToastStore().items).toHaveLength(0)
    wrapper.unmount()
  })

  it('复制失败（浏览器不允许）：给可见错误 toast，不静默、不弹原生 alert', async () => {
    vi.mocked(tdApi.getSettlementStatement).mockResolvedValue({
      kind: 'available',
      content: STATEMENT,
    })
    installClipboardStub({ writeText: vi.fn().mockRejectedValue(new Error('NotAllowedError')) })
    const alertSpy = vi.spyOn(globalThis, 'alert').mockImplementation(() => {})
    const wrapper = mount(SettlementTab, { props: props() })
    await flushPromises()

    await wrapper.find('[data-test="td-settlement-copy"]').trigger('click')
    await flushPromises()

    expect(alertSpy).not.toHaveBeenCalled()
    expect(useToastStore().items.map(item => item.message))
      .toContain('复制失败：浏览器不允许访问剪贴板')
    alertSpy.mockRestore()
    wrapper.unmount()
  })

  it('404（无记录）：空态「该账户在该交易日没有结算单」，不伪造正文、复制不可用', async () => {
    vi.mocked(tdApi.getSettlementStatement).mockResolvedValue({ kind: 'empty' })
    const wrapper = mount(SettlementTab, { props: props() })
    await flushPromises()

    const empty = wrapper.find('[data-test="td-settlement-empty"]')
    expect(empty.exists()).toBe(true)
    expect(empty.text()).toContain('该账户在该交易日没有结算单')
    expect(wrapper.find('[data-test="td-settlement-content"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-settlement-loading"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-settlement-copy"]').attributes('disabled')).toBeDefined()
    wrapper.unmount()
  })

  it('降级（200 + available:false）：展示统一降级条 + 自动退避重试，不显示空态冒充「没有结算单」', async () => {
    vi.useFakeTimers()
    vi.mocked(tdApi.getSettlementStatement)
      .mockResolvedValueOnce({ kind: 'degraded', reason: 'busy' })
      .mockResolvedValueOnce({ kind: 'available', content: STATEMENT })
    const wrapper = mount(SettlementTab, { props: props() })
    await flushPromises()

    const banner = wrapper.find('[data-test="td-settlement-degraded"]')
    expect(banner.exists()).toBe(true)
    // 文案来自共用的 tdDegradedText（reason 五码 → 中文）
    expect(banner.text()).toContain('交易数据暂不可用')
    expect(banner.text()).toContain('交易库繁忙')
    expect(wrapper.find('[data-test="td-settlement-empty"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-settlement-copy"]').attributes('disabled')).toBeDefined()

    // 指数退避第一档 = 2s：定时器到点后自动重拉，恢复后展示正文并撤掉降级条
    await vi.advanceTimersByTimeAsync(2_000)
    await flushPromises()

    expect(tdApi.getSettlementStatement).toHaveBeenCalledTimes(2)
    expect(wrapper.find('[data-test="td-settlement-degraded"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-settlement-content"]').element.textContent).toBe(STATEMENT)
    wrapper.unmount()
  })

  it('HTTP/网络错误：错误条 + 重试按钮；点击重试按同一作用域重拉', async () => {
    vi.mocked(tdApi.getSettlementStatement)
      .mockRejectedValueOnce(new Error('network down'))
      .mockResolvedValueOnce({ kind: 'available', content: STATEMENT })
    const wrapper = mount(SettlementTab, { props: props() })
    await flushPromises()

    const error = wrapper.find('[data-test="td-settlement-error"]')
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('network down')

    await wrapper.find('[data-test="td-settlement-retry"]').trigger('click')
    await flushPromises()

    expect(tdApi.getSettlementStatement).toHaveBeenCalledTimes(2)
    expect(wrapper.find('[data-test="td-settlement-error"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-settlement-content"]').element.textContent).toBe(STATEMENT)
    wrapper.unmount()
  })

  it('加载中：请求在途时展示加载态（不提前渲染空态/正文）', async () => {
    vi.mocked(tdApi.getSettlementStatement).mockReturnValue(new Promise(() => {}))
    const wrapper = mount(SettlementTab, { props: props() })
    await flushPromises()

    expect(wrapper.find('[data-test="td-settlement-loading"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="td-settlement-empty"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-settlement-content"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('切换账户：按新账户 + 同一交易日重拉（断言 api 入参），正文替换为新账户结算单', async () => {
    vi.mocked(tdApi.getSettlementStatement)
      .mockResolvedValueOnce({ kind: 'available', content: 'acc_a 结算单' })
      .mockResolvedValueOnce({ kind: 'available', content: 'acc_b 结算单' })
    const wrapper = mount(SettlementTab, { props: props() })
    await flushPromises()
    expect(wrapper.find('[data-test="td-settlement-content"]').element.textContent).toBe('acc_a 结算单')

    await wrapper.find('[data-test="td-settlement-account"]').setValue('acc_b')
    await flushPromises()

    expect(tdApi.getSettlementStatement).toHaveBeenLastCalledWith({
      accountId: 'acc_b',
      date: DATE,
    })
    expect(wrapper.find('[data-test="td-settlement-content"]').element.textContent).toBe('acc_b 结算单')
    wrapper.unmount()
  })

  it('切换交易日（props.date 变化）：同一选中账户按新日期重拉', async () => {
    vi.mocked(tdApi.getSettlementStatement)
      .mockResolvedValueOnce({ kind: 'available', content: '旧交易日结算单' })
      .mockResolvedValueOnce({ kind: 'available', content: '新交易日结算单' })
    const wrapper = mount(SettlementTab, { props: props() })
    await flushPromises()

    await wrapper.setProps({ date: '20261008' })
    await flushPromises()

    expect(tdApi.getSettlementStatement).toHaveBeenLastCalledWith({
      accountId: 'acc_a',
      date: '20261008',
    })
    // #848：日期切换不再由区块内的「交易日」行呈现（页面顶部选择器是唯一显示位）
    expect(wrapper.text()).not.toContain('交易日 2026-10-08')
    expect(wrapper.find('.td-settlement__meta').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-settlement-content"]').element.textContent).toBe('新交易日结算单')
    wrapper.unmount()
  })

  it('无历史账户：空态「暂无账户」，不发请求', async () => {
    const wrapper = mount(SettlementTab, {
      props: props({ accountOptions: [], accountMeta: [] }),
    })
    await flushPromises()

    const empty = wrapper.find('[data-test="td-settlement-no-accounts"]')
    expect(empty.exists()).toBe(true)
    expect(empty.text()).toContain('暂无账户')
    expect(tdApi.getSettlementStatement).not.toHaveBeenCalled()
    expect(wrapper.find('[data-test="td-settlement-account"]').exists()).toBe(false)
    wrapper.unmount()
  })
})

describe('SettlementTab 导出 CSV（#740：该交易日全部账户的结算单原文，一行一份）', () => {

  let download: DownloadStub | null = null

  /** 安装下载桩（五个 tab 的导出用例共用同一实现，见 exportTestHelpers） */
  function stubDownload(): DownloadStub {
    download = installDownloadStub()
    return download
  }

  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    // FileReader 在假定时器下不可靠：导出用例一律用真实定时器
    vi.useRealTimers()
  })

  afterEach(() => {
    download?.restore()
    download = null
    restoreClipboard()
    vi.restoreAllMocks()
  })

  it('导出 CSV：遍历该日全部账户，available 收一行、empty（404）跳过；文件名/表头/原文引号包裹', async () => {
    const download = stubDownload()
    vi.mocked(tdApi.getSettlementStatement).mockImplementation(
      async ({ accountId }): Promise<TdSettlementStatement> => (
        accountId === 'acc_b' ? { kind: 'empty' } : { kind: 'available', content: STATEMENT }
      ),
    )
    const wrapper = mount(SettlementTab, { props: props() })
    await flushPromises()

    // 只导出、不参与行复制：共用操作条里没有「复制选中行」
    expect(wrapper.find('[data-test="td-copy-selected"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-export-start"]').exists()).toBe(true)

    await wrapper.find('[data-test="td-export-start"]').trigger('click')
    await flushPromises()

    // 挂载时查过一次 acc_a；导出按 accountOptions 顺序逐个查（acc_b 的 404 被跳过）
    expect(vi.mocked(tdApi.getSettlementStatement).mock.calls.map(call => call[0]))
      .toEqual([
        { accountId: 'acc_a', date: DATE },
        { accountId: 'acc_a', date: DATE },
        { accountId: 'acc_b', date: DATE },
      ])
    expect(download.blobs).toHaveLength(1)
    expect(download.filename()).toMatch(/^结算单-20261009-\d{8}-\d{6}\.csv$/)

    const csv = await readCsvBlob(download.blobs[0]!)
    // 4 列中文表头；acc_b 无结算单被跳过 → 表头 + 1 行 = 2 条记录
    expect(csv).toContain('账户,账户名称,交易日,结算单原文')
    expect(csv.split('\r\n').filter(Boolean)).toHaveLength(2)
    // 原文里的换行/逗号不做 trim/替换，由 RFC 4180 引号包裹
    expect(csv).toContain(',"交易结算单\n账户：acc_a')
    expect(csv).toContain('平仓盈亏：-2,500.50')
    // 完成后回到 idle + 成功提示
    expect(wrapper.find('[data-test="td-export-progress"]').exists()).toBe(false)
    expect(wrapper.get('[data-test="td-export-result"]').text()).toBe('已导出 1 行')
    wrapper.unmount()
  })

  it('导出失败可见：降级账户抛可读原因 → 错误条 + toast 含「导出失败」，不渲染结果节点', async () => {
    stubDownload()
    vi.mocked(tdApi.getSettlementStatement)
      .mockResolvedValueOnce({ kind: 'available', content: STATEMENT })
      .mockResolvedValue({ kind: 'degraded', reason: 'busy' })
    const wrapper = mount(SettlementTab, { props: props() })
    await flushPromises()

    await wrapper.find('[data-test="td-export-start"]').trigger('click')
    await flushPromises()

    const error = wrapper.get('[data-test="td-export-error"]')
    expect(error.text()).toBe('导出失败：交易库繁忙')
    expect(error.attributes('role')).toBe('alert')
    const messages = useToastStore().items.map(item => item.message)
    expect(messages).toContain('导出失败：交易库繁忙')
    expect(wrapper.find('[data-test="td-export-result"]').exists()).toBe(false)
    // 复制原文按钮仍在（导出失败不影响当前单账户正文的复制能力）
    expect(wrapper.find('[data-test="td-settlement-copy"]').exists()).toBe(true)
    wrapper.unmount()
  })

  it('复制原文是独立路径：仍写剪贴板原文、不进 CSV 逻辑', async () => {
    const writeText = vi.fn().mockResolvedValue(undefined)
    installClipboardStub({ writeText })
    vi.mocked(tdApi.getSettlementStatement).mockResolvedValue({
      kind: 'available',
      content: STATEMENT,
    })
    const wrapper = mount(SettlementTab, { props: props() })
    await flushPromises()

    await wrapper.find('[data-test="td-settlement-copy"]').trigger('click')
    await flushPromises()

    expect(writeText).toHaveBeenCalledWith(STATEMENT)
    // 成功不弹 toast（ADR 0080 决策 4：纯操作回执）；失败才可见
    expect(useToastStore().items).toHaveLength(0)
    wrapper.unmount()
  })
})

// ===== #793 「账户」标签不换行（叠字根因）=====

/** SettlementTab.vue 源码：scoped style 在 jsdom 里不注入，样式只做规则文本断言（同 DataView.spec） */
const settlementSource = readFileSync(
  join(dirname(fileURLToPath(import.meta.url)), '..', 'SettlementTab.vue'),
  'utf8',
)

describe('SettlementTab 「账户」标签不换行（#793 叠字根因）', () => {
  it('「账户」标签拒绝换行与收缩（#793 叠字根因）', () => {
    // 取 .td-settlement__account-label 规则体：flex-shrink: 0 拒绝被压窄、
    // white-space: nowrap 拒绝换行——两者叠加才是「账」「户」不上下叠字的机械证据
    const match = settlementSource.match(/(?:^|\n)\.td-settlement__account-label\s*\{([^}]*)\}/)
    expect(match, 'SettlementTab.vue 缺少 .td-settlement__account-label 样式规则').not.toBeNull()
    const rule = match![1]
    expect(rule).toContain('flex-shrink: 0')
    expect(rule).toContain('white-space: nowrap')
  })
})
