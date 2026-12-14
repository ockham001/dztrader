import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { nextTick } from 'vue'
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import FundsTab from '../FundsTab.vue'
import { tdApi } from '@/api/td'
import type { TdHistoryAccountEntry } from '@/api/td'
import { COLUMN_WIDTHS_STORAGE_KEY } from '@/composables/dataBrowserColumnWidths'
import { installClipboardStub, restoreClipboard } from '@/test-utils/clipboard'
import { installDownloadStub, readCsvBlob } from './exportTestHelpers'
import type { DownloadStub } from './exportTestHelpers'
import { createMediaBlock, createStyleRuleBody } from './styleRuleBody'
import { useToastStore } from '@/stores/toast'
import type { TdTradingAccountRow } from '@/types/api'

vi.mock('@/api/td', () => ({
  tdApi: { getTradingAccounts: vi.fn(), refreshAllTradingAccounts: vi.fn() },
}))

// FundsTab 从 PositionsTab 复用筛选适配器（同一份实现，见 PositionsTab.vue 的普通 script
// 块）；该模块会 import 虚拟滚动组件，测试里同样以 stub 顶掉，避免依赖真实虚拟化环境。
vi.mock('vue-virtual-scroller', () => ({
  RecycleScroller: {
    name: 'RecycleScroller',
    props: {
      items: { type: Array, default: () => [] },
      itemSize: { type: Number, default: 36 },
      keyField: { type: [String, Function], default: '' },
    },
    setup() {},
    template: '<div class="stub-scroller" />',
  },
}))

/** 选中交易日（历史直查作用域） */
const SELECTED_DAY = '20261009'
/** 当前交易日（「今天」判定来源；资金刷新按钮门控） */
const TODAY = '20261009'

function meta(overrides: Partial<TdHistoryAccountEntry> = {}): TdHistoryAccountEntry {
  return { account_id: 'acc_a', account_name: '', deleted: false, ...overrides }
}

/** 页面下发的最小 props（与 TradingDataView 实际传入同形，#737/#738） */
function props(overrides: Record<string, unknown> = {}) {
  return {
    date: SELECTED_DAY,
    accountOptions: ['acc_a', 'acc_b'],
    accountMeta: [meta(), meta({ account_id: 'acc_b', account_name: '乙账户' })],
    today: TODAY,
    ...overrides,
  }
}

function fund(overrides: Partial<TdTradingAccountRow> = {}): TdTradingAccountRow {
  return {
    account_id: 'acc_a',
    date: SELECTED_DAY,
    has_data: true,
    balance: 1234567.89,
    available: 1000000,
    frozen: 2000.5,
    commission: 12.34,
    margin: 560000,
    withdraw_quota: 800000,
    deposit: 10000,
    withdraw: 0,
    seq: 3,
    ...overrides,
  }
}

/**
 * 无资金记录账户行（`has_data:false`、资金字段全 null）。
 *
 * **历史直查不会返回它**：占位行只属于缺省（实时）口径，历史模式只返回该日有资金行的账户
 * （契约 rest §2.9.1/§2.9.4）。这里仅作为「服务端形状异常」的防御性渲染夹具，不对应历史语义。
 */
function emptyFund(accountId: string): TdTradingAccountRow {
  return {
    account_id: accountId,
    date: null,
    has_data: false,
    balance: null,
    available: null,
    frozen: null,
    commission: null,
    margin: null,
    withdraw_quota: null,
    deposit: null,
    withdraw: null,
    seq: null,
  }
}

function listResponse(items: TdTradingAccountRow[], overrides: Record<string, unknown> = {}) {
  return {
    available: true as const,
    trading_day: SELECTED_DAY,
    online_accounts: ['acc_a', 'acc_b'],
    items,
    next_cursor: null,
    ...overrides,
  }
}

describe('FundsTab 历史直查渲染与「刷新资金」（#738，契约 rest §2.9.4/§2.9.11）', () => {
  beforeEach(() => {
    // #740：组件内 useTableExport 会取 toast store，挂载前必须有活动 Pinia
    setActivePinia(createPinia())
    vi.useFakeTimers()
    vi.resetAllMocks()
  })
  afterEach(() => {
    vi.useRealTimers()
  })

  it('历史口径每账户一行：金额走 formatTdMoney / formatDepositWithdraw（0 是真实值，不是占位）', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([
      fund(),
      // 全零资金行：历史快照里 0 是真实数值，必须显示 0.00 而不是占位「—」
      fund({
        account_id: 'acc_b',
        balance: 0,
        available: 0,
        frozen: 0,
        commission: 0,
        margin: 0,
        withdraw_quota: 0,
        deposit: 0,
        withdraw: 500,
        seq: 4,
      }),
    ]))
    const wrapper = mount(FundsTab, { props: props() })
    await flushPromises()

    // 历史直查作用域：date 必带；全选时 accounts 省略（契约 rest §2.9.2 缺省 = 该日全部账户）
    expect(tdApi.getTradingAccounts).toHaveBeenCalledWith({
      date: SELECTED_DAY,
      accounts: undefined,
    })
    const rows = wrapper.findAll('.td-fund')
    expect(rows).toHaveLength(2)
    // #793：顶部「交易日 xxx · 显示 N 条」文字行已删除；「数据日期」改名「日期」并前移到首列
    expect(wrapper.find('.td-funds__meta').exists()).toBe(false)
    expect(wrapper.text()).not.toContain('交易日 2026-10-09')

    // 金额口径：2 位小数 + 千分位（纯函数在 tdFundView，组件不另写格式化）
    expect(rows[0].findAll('.td-fund__col--money').map(cell => cell.text())).toEqual([
      '1,234,567.89',
      '1,000,000.00',
      '2,000.50',
      '560,000.00',
      '12.34',
      '800,000.00',
    ])
    // 出入金：deposit=10000 → +10,000.00；withdraw=0 是真实值 → -0（不是占位）
    expect(rows[0].find('.td-fund__col--flow').text()).toBe('入 +10,000.00 / 出 -0')
    expect(rows[0].find('.td-fund__col--date').text()).toBe('2026-10-09')

    // 每账户一行：展示名回落 accountMeta（account_name 空则 account_id，不留空单元格）
    expect(rows[0].find('.td-fund__col--account').text()).toBe('acc_a')
    expect(rows[0].find('.td-fund__col--account-id').text()).toBe('acc_a')
    expect(rows[1].find('.td-fund__col--account').text()).toBe('乙账户')
    // #848：账户拆两列——名称列（上）之外，ID 列展示行内 account_id 原值（可复制）
    expect(rows[1].find('.td-fund__col--account-id').text()).toBe('acc_b')
    expect(rows[1].findAll('.td-fund__col--money').map(cell => cell.text()))
      .toEqual(['0.00', '0.00', '0.00', '0.00', '0.00', '0.00'])
    expect(rows[1].find('.td-fund__col--flow').text()).toBe('入 +0 / 出 -500.00')
    wrapper.unmount()
  })

  it('防御性渲染：历史口径契约不返回 has_data:false 占位行（§2.9.4）；若形状异常也不拿 0 冒充', async () => {
    // 历史直查只返回该日**有资金行**的账户，不生成占位行（契约 rest §2.9.1/§2.9.4）；
    // 本用例仅防御服务端形状异常（或未来实时口径复用本组件），**不是**历史语义断言。
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([
      fund(),
      emptyFund('acc_b'),
    ]))
    const wrapper = mount(FundsTab, { props: props() })
    await flushPromises()

    const rows = wrapper.findAll('.td-fund')
    expect(rows).toHaveLength(2)
    // has_data:false：整行占位（不把 null 当 0），展示名仍回落 accountMeta → id
    expect(rows[1].find('.td-fund__col--account').text()).toBe('乙账户')
    expect(rows[1].find('.td-fund__col--account-id').text()).toBe('acc_b')
    expect(rows[1].findAll('.td-fund__col--money').map(cell => cell.text()))
      .toEqual(['—', '—', '—', '—', '—', '—'])
    expect(rows[1].find('.td-fund__col--flow').text()).toBe('—')
    expect(rows[1].find('.td-fund__col--date').text()).toBe('—')
    expect(rows[1].attributes('title')).toBe('该账户无资金记录')
    wrapper.unmount()
  })

  it('账户筛选：取消一个账户后按 accounts + date 重拉', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([fund()]))
    const wrapper = mount(FundsTab, { props: props() })
    await flushPromises()

    await wrapper.find('[aria-controls="td-fund-account-filter"]').trigger('click')
    const boxes = wrapper.findAll('[data-test="td-fund-account-filter"] input[type="checkbox"]')
    expect(boxes).toHaveLength(2)

    await boxes[1].trigger('change')
    await flushPromises()

    expect(tdApi.getTradingAccounts).toHaveBeenLastCalledWith({
      date: SELECTED_DAY,
      accounts: ['acc_a'],
    })
    wrapper.unmount()
  })

  it('「刷新资金」仅当选中日 = 今天时可用；历史日期与无当前交易日都置灰并给 title 说明', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([fund()]))

    const current = mount(FundsTab, { props: props() })
    await flushPromises()
    const currentButton = current.find('[data-test="td-refresh-all"]')
    expect(currentButton.attributes('disabled')).toBeUndefined()
    expect(currentButton.attributes('title')).toContain('不自动刷新列表')
    expect(currentButton.attributes('title')).toContain('请稍等几秒后重新查询')
    current.unmount()

    const history = mount(FundsTab, { props: props({ date: '20261008' }) })
    await flushPromises()
    const historyButton = history.find('[data-test="td-refresh-all"]')
    expect(historyButton.attributes('disabled')).toBeDefined()
    expect(historyButton.attributes('title')).toContain('仅可刷新当前交易日')
    history.unmount()

    const noToday = mount(FundsTab, { props: props({ today: null }) })
    await flushPromises()
    expect(noToday.find('[data-test="td-refresh-all"]').attributes('disabled')).toBeDefined()
    noToday.unmount()
  })

  it('点击「刷新资金」= fire-and-forget：只调 refresh_all 一次、回执逐字、不自动重拉/轮询', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([fund()]))
    vi.mocked(tdApi.refreshAllTradingAccounts).mockResolvedValue({
      ok: true,
      requested: 3,
      skipped: 1,
    })
    const wrapper = mount(FundsTab, { props: props() })
    await flushPromises()
    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(1)

    await wrapper.find('[data-test="td-refresh-all"]').trigger('click')
    await flushPromises()

    expect(tdApi.refreshAllTradingAccounts).toHaveBeenCalledTimes(1)
    expect(tdApi.refreshAllTradingAccounts).toHaveBeenCalledWith()
    const receipt = wrapper.find('[data-test="td-refresh-receipt"]')
    expect(receipt.exists()).toBe(true)
    expect(receipt.text()).toBe('已请求 3 个在线账户刷新资金，1 个离线已跳过')

    // fire-and-forget：不得自动重拉、不得起定时器/轮询（用户自行等待后再点「刷新」）
    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(1)
    await vi.advanceTimersByTimeAsync(60_000)
    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(1)
    expect(tdApi.refreshAllTradingAccounts).toHaveBeenCalledTimes(1)
    wrapper.unmount()
  })

  it('响应带 failed>0 时回执追加「其中 N 个账户写帧失败」', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([fund()]))
    vi.mocked(tdApi.refreshAllTradingAccounts).mockResolvedValue({
      ok: true,
      requested: 2,
      skipped: 0,
      failed: 1,
    })
    const wrapper = mount(FundsTab, { props: props() })
    await flushPromises()

    await wrapper.find('[data-test="td-refresh-all"]').trigger('click')
    await flushPromises()

    expect(wrapper.find('[data-test="td-refresh-receipt"]').text())
      .toBe('已请求 2 个在线账户刷新资金，0 个离线已跳过，其中 1 个账户写帧失败')
    wrapper.unmount()
  })

  it('刷新请求失败 → 该区域显示错误提示，不自动重试、不重拉列表', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([fund()]))
    vi.mocked(tdApi.refreshAllTradingAccounts).mockRejectedValue(new Error('shm writer not available'))
    const wrapper = mount(FundsTab, { props: props() })
    await flushPromises()

    await wrapper.find('[data-test="td-refresh-all"]').trigger('click')
    await flushPromises()

    const error = wrapper.find('[data-test="td-refresh-error"]')
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('刷新资金请求失败')
    expect(error.text()).toContain('shm writer not available')
    // 失败不是成功回执
    expect(wrapper.find('[data-test="td-refresh-receipt"]').exists()).toBe(false)
    // 不自动重试、不重拉
    expect(tdApi.refreshAllTradingAccounts).toHaveBeenCalledTimes(1)
    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(1)
    await vi.advanceTimersByTimeAsync(60_000)
    expect(tdApi.refreshAllTradingAccounts).toHaveBeenCalledTimes(1)
    expect(tdApi.getTradingAccounts).toHaveBeenCalledTimes(1)
    wrapper.unmount()
  })

  it('降级响应（available:false）展示统一降级提示条，不显示空态冒充「无资金数据」', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue({ available: false, reason: 'busy' })
    const wrapper = mount(FundsTab, { props: props() })
    await flushPromises()

    const banner = wrapper.find('[data-test="td-degraded-banner"]')
    expect(banner.exists()).toBe(true)
    expect(banner.text()).toContain('交易数据暂不可用')
    expect(banner.text()).toContain('交易库繁忙')
    expect(wrapper.findAll('.td-fund')).toHaveLength(0)
    expect(wrapper.find('[data-test="td-funds-empty"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('切换交易日（props.date 变化）→ 新作用域重拉，选中日不再等于今天时刷新按钮置灰', async () => {
    vi.mocked(tdApi.getTradingAccounts)
      .mockResolvedValueOnce(listResponse([fund()]))
      .mockResolvedValueOnce(listResponse([fund({ date: '20261008', account_id: 'acc_b' })]))
    const wrapper = mount(FundsTab, { props: props() })
    await flushPromises()
    expect(wrapper.find('[data-test="td-refresh-all"]').attributes('disabled')).toBeUndefined()

    await wrapper.setProps({ date: '20261008' })
    await flushPromises()

    expect(tdApi.getTradingAccounts).toHaveBeenLastCalledWith({
      date: '20261008',
      accounts: undefined,
    })
    // #793：顶部「交易日 xxx · 显示 N 条」文字行已删除；「数据日期」改名「日期」并前移到首列
    expect(wrapper.find('.td-funds__meta').exists()).toBe(false)
    expect(wrapper.text()).not.toContain('交易日 2026-10-08')
    expect(wrapper.find('[data-test="td-refresh-all"]').attributes('disabled')).toBeDefined()
    wrapper.unmount()
  })

  it('有历史账户但该日无资金行 → 「该交易日暂无资金数据」空态', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([]))
    const wrapper = mount(FundsTab, { props: props() })
    await flushPromises()

    const empty = wrapper.find('[data-test="td-funds-empty"]')
    expect(empty.exists()).toBe(true)
    expect(empty.text()).toContain('该交易日暂无资金数据')
    expect(empty.text()).not.toContain('暂无历史账户')
    wrapper.unmount()
  })
})

describe('FundsTab 导出与复制（#740：导出全量 CSV + 复制选中行 TSV）', () => {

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

  it('导出 CSV：按当前筛选调资金端点（date + accounts，一页即全量），文件名/中文表头/数据行齐备', async () => {
    const download = stubDownload()
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([
      fund(),
      fund({
        account_id: 'acc_b',
        balance: 0,
        available: 0,
        frozen: 0,
        commission: 0,
        margin: 0,
        withdraw_quota: 0,
        deposit: 0,
        withdraw: 500,
        seq: 4,
      }),
    ]))
    const wrapper = mount(FundsTab, { props: props() })
    await flushPromises()

    await wrapper.find('[data-test="td-export-start"]').trigger('click')
    await flushPromises()

    // 资金端点不分页：导出请求只带当前作用域（date + 生效账户筛选），不出现 limit/cursor
    expect(tdApi.getTradingAccounts).toHaveBeenLastCalledWith({
      date: SELECTED_DAY,
      accounts: undefined,
    })
    expect(download.blobs).toHaveLength(1)
    expect(download.filename()).toMatch(/^资金-20261009-\d{8}-\d{6}\.csv$/)

    const csv = await readCsvBlob(download.blobs[0]!)
    // 表头 = 页面中文列标签（#793：「数据日期」改名「日期」并前移到首列）；两行数据；金额含逗号 → RFC 4180 引号包裹
    expect(csv).toContain('日期,账户名称,账户 ID,权益,可用,冻结,保证金,手续费,可取,出入金')
    // #848：两列相邻且名称在前（导出顺序 = 表格列顺序）
    expect(csv).toContain('账户名称,账户 ID')
    // #793：导出列由表格列数组派生——CSV 表头必须逐列等于页面表头标签（缺键在 setup 期抛错）。
    const domLabels = wrapper.findAll('.td-funds__header .td-fund__col--head')
      .map(cell => cell.text())
    expect(csv.replace(/^\uFEFF/, '').split('\r\n')[0]!.split(',')).toEqual(domLabels)
    expect(csv.split('\r\n').filter(Boolean)).toHaveLength(3)
    // #848：名称为空回落 id（acc_a）；有名字取 accountMeta.account_name——ID 列始终是行内原值
    expect(csv).toContain('acc_a,acc_a')
    expect(csv).toContain('乙账户,acc_b')
    expect(csv).toContain('"1,234,567.89"')
    expect(csv).toContain('入 +10,000.00 / 出 -0')
    // 完成后回到 idle：进度提示消失、提示成功
    expect(wrapper.find('[data-test="td-export-progress"]').exists()).toBe(false)
    expect(wrapper.get('[data-test="td-export-result"]').text()).toBe('已导出 2 行')
    wrapper.unmount()
  })

  it('导出失败可见：降级原因进错误条 + toast，且全家桶里没有「已导出」', async () => {
    stubDownload()
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue({ available: false, reason: 'busy' })
    const wrapper = mount(FundsTab, { props: props() })
    await flushPromises()

    await wrapper.find('[data-test="td-export-start"]').trigger('click')
    await flushPromises()

    const error = wrapper.get('[data-test="td-export-error"]')
    expect(error.text()).toBe('导出失败：交易库繁忙')
    expect(error.attributes('role')).toBe('alert')
    const messages = useToastStore().items.map(item => item.message)
    expect(messages).toContain('导出失败：交易库繁忙')
    // 失败态覆盖成功态：没有结果节点（成功不再走 toast，ADR 0080 决策 4）
    expect(wrapper.find('[data-test="td-export-result"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('导出中取消：请求挂起时点取消 → resolve 后不生成文件、提示已取消（不说成已导出）', async () => {
    const download = stubDownload()
    const initial = listResponse([fund()])
    let resolveExport: ((value: Awaited<ReturnType<typeof tdApi.getTradingAccounts>>) => void) | null = null
    vi.mocked(tdApi.getTradingAccounts)
      .mockResolvedValueOnce(initial)
      .mockImplementationOnce(() => new Promise(resolve => { resolveExport = resolve }))
    const wrapper = mount(FundsTab, { props: props() })
    await flushPromises()

    await wrapper.find('[data-test="td-export-start"]').trigger('click')
    await flushPromises()
    expect(wrapper.get('[data-test="td-export-progress"]').text()).toContain('已拉 0 行')

    await wrapper.find('[data-test="td-export-cancel"]').trigger('click')
    resolveExport!(initial)
    await flushPromises()

    expect(download.blobs).toHaveLength(0)
    expect(wrapper.find('[data-test="td-export-progress"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-export-error"]').exists()).toBe(false)
    expect(wrapper.get('[data-test="td-export-result"]').text())
      .toBe('已取消导出（已拉 1 行，未生成文件）')
    wrapper.unmount()
  })

  it('复制选中行：无选中禁用；勾选一行后 TSV 带中文表头并提示已复制；表头复选框全选/取消', async () => {
    const writeText = vi.fn(async (_text: string) => true)
    installClipboardStub({ writeText })
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([
      fund(),
      fund({ account_id: 'acc_b', seq: 4 }),
    ]))
    const wrapper = mount(FundsTab, { props: props() })
    await flushPromises()

    const copyButton = () => wrapper.get('[data-test="td-copy-selected"]')
    expect(copyButton().attributes('disabled')).toBeDefined()
    const boxes = wrapper.findAll('[data-test="td-fund-select"]')
    expect(boxes).toHaveLength(2)
    // 行选择复选框必须有可读标签（图标/位置都不足以让屏幕阅读器识别）
    expect(boxes[0]!.attributes('aria-label')).toContain('选择资金行')

    // 表头复选框：全选已加载行 → 再点取消
    const selectAll = wrapper.get('[data-test="td-funds-select-all"]')
    expect(selectAll.attributes('aria-label')).toBe('全选已加载的资金行')
    await selectAll.trigger('change')
    expect(copyButton().text()).toContain('2')
    await selectAll.trigger('change')
    expect(copyButton().attributes('disabled')).toBeDefined()

    // 单行勾选 → 复制（TSV 首行是中文表头，1 行数据）
    await wrapper.findAll('[data-test="td-fund-select"]')[0]!.trigger('change')
    expect(copyButton().attributes('disabled')).toBeUndefined()
    await copyButton().trigger('click')
    await flushPromises()

    expect(writeText).toHaveBeenCalledTimes(1)
    const text = writeText.mock.calls[0]![0] as string
    expect(text.split('\r\n')[0]).toBe('日期\t账户名称\t账户 ID\t权益\t可用\t冻结\t保证金\t手续费\t可取\t出入金')
    expect(text.split('\r\n')).toHaveLength(2)
    expect(text).toContain('1,234,567.89')
    expect(wrapper.get('[data-test="td-export-result"]').text()).toBe('已复制 1 行')
    wrapper.unmount()
  })
})

// ===== #793 列宽与横向滚动（结构：scroll 容器 → grid(max-content) → header + body）=====

/** FundsTab.vue 源码：scoped style 在 jsdom 里不注入，样式只做规则文本断言（同 DataView.spec） */
const fundsSource = readFileSync(
  join(dirname(fileURLToPath(import.meta.url)), '..', 'FundsTab.vue'),
  'utf8',
)

/** 取 FundsTab.vue scoped style 里某选择器的规则体（选择器按整行字面量匹配） */
const styleRuleBody = createStyleRuleBody(fundsSource, 'FundsTab.vue')

/** 取 FundsTab.vue scoped style 里某条 `@media` 的整段规则体（响应式形态只能做规则文本断言） */
const mediaBlock = createMediaBlock(fundsSource, 'FundsTab.vue')

describe('FundsTab 列宽与横向滚动（#793）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    localStorage.clear()
  })
  afterEach(() => {
    localStorage.clear()
  })

  it('表头与数据行在同一个横向滚动容器内，x 轴由容器承担', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([fund()]))
    const wrapper = mount(FundsTab, { props: props() })
    await flushPromises()

    // 表头与首行同属 [data-test="td-funds-grid-scroll"]：横滚时两处一起移动（列始终对齐）
    const scroll = wrapper.find('[data-test="td-funds-grid-scroll"]')
    expect(scroll.exists()).toBe(true)
    expect(scroll.find('.td-funds__header').exists()).toBe(true)
    expect(scroll.find('.td-funds__body .td-fund').exists()).toBe(true)

    // x 轴滚动归容器、y 轴归 .td-funds__body（jsdom 无布局，只断言规则文本）
    const rule = styleRuleBody('.td-funds__scroll')
    expect(rule).toContain('overflow-x: auto')
    expect(rule).toContain('overflow-y: hidden')
    // 内容宽度由 max-content 决定：列宽显式 px 撑出横滚
    expect(styleRuleBody('.td-funds__grid')).toContain('width: max-content')
    wrapper.unmount()
  })

  it('每列有显式 px 宽度：表头与首行数据行逐列同宽', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([fund()]))
    const wrapper = mount(FundsTab, { props: props() })
    await flushPromises()

    const headerWidths = wrapper.findAll('.td-funds__header .td-fund__col--head')
      .map(cell => (cell.element as HTMLElement).style.width)
    // 10 列（#848 账户拆两列；日期为首列，「数据日期」改名前移，不是加列）：宽度是显式 px
    expect(headerWidths).toHaveLength(10)
    for (const width of headerWidths) expect(width).toMatch(/^\d+px$/)

    // 首行数据行逐列同宽（选择列只有 flex 固定宽、没有行内 width，按空 width 过滤）
    const rowWidths = wrapper.find('.td-fund').findAll('.td-fund__col')
      .filter(cell => (cell.element as HTMLElement).style.width !== '')
      .map(cell => (cell.element as HTMLElement).style.width)
    expect(rowWidths).toEqual(headerWidths)
    wrapper.unmount()
  })

  it('窄屏（<768）只隐藏账户 ID 列、保留账户名称列；隐藏只加渲染类，导出列不受影响', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([fund()]))
    const wrapper = mount(FundsTab, { props: props() })
    await flushPromises()

    const headerName = wrapper.find('.td-funds__header .td-fund__col--account')
    const headerId = wrapper.find('.td-funds__header .td-fund__col--account-id')
    const rowName = wrapper.find('.td-fund .td-fund__col--account')
    const rowId = wrapper.find('.td-fund .td-fund__col--account-id')
    expect(headerName.classes()).not.toContain('td-list__col--narrow-hidden')
    expect(rowName.classes()).not.toContain('td-list__col--narrow-hidden')
    expect(headerId.classes()).toContain('td-list__col--narrow-hidden')
    expect(rowId.classes()).toContain('td-list__col--narrow-hidden')

    // 断点数值与 useBreakpoint 的 md=768 同源（<768 只隐藏 ID 列）；jsdom 不做布局，只断言规则文本
    const block = mediaBlock('(max-width: 767.98px)')
    expect(block).toContain('.td-list__col--narrow-hidden')
    expect(block).toContain('display: none')

    // 隐藏只影响渲染：ID 列仍在 COLUMNS / DOM 里（只是被 CSS 收起），导出按同一份列数组派生，
    // 因此 CSV / TSV 恒含账户名称 + 账户 ID 两列（导出列等值见上方导出用例）
    const allHeaderLabels = wrapper.findAll('.td-funds__header .td-fund__col--head')
      .map(cell => cell.text())
    expect(allHeaderLabels).toContain('账户名称')
    expect(allHeaderLabels).toContain('账户 ID')
    wrapper.unmount()
  })

  it('拖拽表头右边界改宽：松手后按「页面标识 + 列 key」写入 localStorage，重挂载后保持', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([fund()]))
    const wrapper = mount(FundsTab, { props: props() })
    await flushPromises()

    const headerCell = () => wrapper.find('.td-funds__header .td-fund__col--head')
    const headerWidth = () => Number.parseFloat((headerCell().element as HTMLElement).style.width)
    const storedWidths = () => JSON.parse(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY) ?? '{}')

    const startWidth = headerWidth()
    expect(Number.isFinite(startWidth)).toBe(true)

    // 按下首列（日期列）右边界手柄，拖动 60px
    const resizer = wrapper.find('[data-test="td-funds-resize-date"]')
    expect(resizer.exists()).toBe(true)
    resizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 160 }))
    await nextTick()
    // 拖动中实时生效；松手才落盘
    expect(headerWidth()).toBe(startWidth + 60)
    expect(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY)).toBeNull()

    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(headerWidth()).toBe(startWidth + 60)
    // 页面标识 = trading-data:funds，列 key = date
    expect(storedWidths()).toEqual({ 'trading-data:funds': { date: startWidth + 60 } })

    // 卸载解除 window 拖拽监听；重挂载（页面刷新等价）后宽度仍取自 localStorage
    wrapper.unmount()
    const refreshed = mount(FundsTab, { props: props() })
    await flushPromises()
    const refreshedHeader = () => refreshed.find('.td-funds__header .td-fund__col--head')
    const refreshedWidth = () => Number.parseFloat(
      (refreshedHeader().element as HTMLElement).style.width,
    )
    expect(refreshedWidth()).toBe(startWidth + 60)

    // 键盘 ArrowRight 微调 +16 并持久化（拖拽的无障碍等价入口）
    await refreshed.find('[data-test="td-funds-resize-date"]').trigger('keydown', { key: 'ArrowRight' })
    expect(refreshedWidth()).toBe(startWidth + 76)
    expect(storedWidths()).toEqual({ 'trading-data:funds': { date: startWidth + 76 } })
    refreshed.unmount()
  })
})
