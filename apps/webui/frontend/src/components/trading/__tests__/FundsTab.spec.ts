import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { nextTick } from 'vue'
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import { DOMWrapper, mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import FundsTab from '../FundsTab.vue'
import { tdApi } from '@/api/td'
import type { TdHistoryAccountEntry } from '@/api/td'
import { COLUMN_WIDTHS_STORAGE_KEY } from '@/composables/dataBrowserColumnWidths'
import {
  TABLE_COLUMN_STATE_STORAGE_KEY,
  TABLE_COLUMN_STATE_VERSION,
} from '@/composables/useTableColumnState'
import { installClipboardStub, restoreClipboard } from '@/test-utils/clipboard'
import { installDownloadStub, readCsvBlob } from './exportTestHelpers'
import type { DownloadStub } from './exportTestHelpers'
import { createStyleRuleBody } from './styleRuleBody'
import { installViewport } from '@/test-utils/viewportStub'
import { useToastStore } from '@/stores/toast'
import { userPreferencesApi } from '@/api/preferences'
import { useAuthStore } from '@/stores/auth'
import type { TdTradingAccountRow } from '@/types/api'

vi.mock('@/api/td', () => ({
  tdApi: { getTradingAccounts: vi.fn(), refreshAllTradingAccounts: vi.fn() },
}))

// #1369：行排序只存本机（不写远端偏好）；登录用户下列状态同步适配器会订阅偏好端点，
// 这里顶掉它，避免用例触发真实 fetch（行排序用例不关心列状态远端同步）。
vi.mock('@/api/preferences', () => ({
  userPreferencesApi: { get: vi.fn(), put: vi.fn() },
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

// #1369：行排序本地存储键的字面值（独立于实现常量做 oracle）
const ROW_SORT_STORAGE_KEY = 'dztrader:table-row-sort:v1'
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

/** Modal 已 Teleport 到 body（#1119）：对话框内元素不在 wrapper 内，统一从 document.body 查 */
const bodyDom = () => new DOMWrapper(document.body)

// 用例结束确认 Teleport 到 body 的弹窗无残留并兜底清理，避免跨用例 DOM 泄漏（#1119）
afterEach(() => {
  const leaked = document.body.querySelector('[role="dialog"]')
  document.body.querySelectorAll('.modal-overlay').forEach((el) => el.remove())
  expect(leaked, '用例结束时 body 留有残留对话框').toBeNull()
})

describe('FundsTab 历史直查渲染与「刷新资金」（#738，契约 rest §2.9.4/§2.9.11）', () => {
  beforeEach(() => {
    // #740：组件内 useTableExport 会取 toast store，挂载前必须有活动 Pinia
    setActivePinia(createPinia())
    vi.useFakeTimers()
    vi.resetAllMocks()
    // #858：窄屏显隐由列状态对象按 useBreakpoint（md=768）计算；jsdom 无 matchMedia，
    // 不装桩 setup 期就抛错。宽屏基线 1024。
    installViewport(1024)
  })
  afterEach(() => {
    vi.useRealTimers()
    vi.unstubAllGlobals()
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

  it('账户名称单元格复用共享详情入口（#889：其余三表与委托表同一实现）', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([fund()]))
    const wrapper = mount(FundsTab, { props: props() })
    await flushPromises()

    const nameCell = wrapper.get('.td-fund .td-fund__col--account')
    expect(nameCell.element.tagName).toBe('BUTTON')
    expect(nameCell.attributes('aria-label')).toBe('查看账户 acc_a 的账户 ID')
    await nameCell.trigger('click')
    expect(bodyDom().get('[data-test="td-account-detail-name"]').text()).toBe('acc_a')
    expect(bodyDom().get('[data-test="td-account-detail-id"]').text()).toBe('acc_a')
    wrapper.unmount()
  })

  it('防御性渲染：历史口径契约不返回 has_data:false 占位行（§2.9.4）；若形状异常也不拿 0 冒充', async () => {
    // 历史直查只返回该日**有资金行**的账户，不生成占位行（契约 rest §2.9.1/§2.9.4）；
    // 本用例仅防御服务端形状异常（或未来实时口径复用本组件），**不是**历史语义断言。
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([
      fund(),
      // has_data:false：即便服务端异常给了非空字段，整行仍按「无资金记录」参与排序（与显示占位同源）
      { ...emptyFund('acc_b'), date: SELECTED_DAY, balance: 700, deposit: 10000, withdraw: 0 },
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
    installViewport(1024)
  })

  afterEach(() => {
    download?.restore()
    download = null
    restoreClipboard()
    vi.restoreAllMocks()
    vi.unstubAllGlobals()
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
    // #793 / #858：导出列由生效顺序的列状态派生——CSV 首行必须逐列等于页面表头标签
    // （缺键在 setup 期抛错）。比原来强在哪：在既有的逐列逐字相等之外，再钉住 10 列长度
    // （少一列 / 多一列 / 顺序漂移都会当场红，不再只依赖子串匹配的两条 contain）。
    const domLabels = wrapper.findAll('.td-funds__header .td-fund__col--head')
      .map(cell => cell.text())
    expect(domLabels).toHaveLength(10)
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

describe('FundsTab 列宽与横向滚动（#793）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    localStorage.clear()
    installViewport(1024)
  })
  afterEach(() => {
    localStorage.clear()
    vi.unstubAllGlobals()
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

  it('窄屏（<768）与宽屏一致渲染账户 ID 列（不再声明 hiddenBelow）；数据仍在 DOM 里', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([fund()]))
    const headerLabels = (wrapper: ReturnType<typeof mount>): string[] =>
      wrapper.findAll('.td-funds__header .td-fund__col--head').map(cell => cell.text())

    // 宽屏（1024）
    const wide = mount(FundsTab, { props: props() })
    await flushPromises()
    expect(wide.find('.td-funds__header .td-fund__col--account-id').exists()).toBe(true)
    const wideCell = wide.find('.td-fund .td-fund__col--account-id').element as HTMLElement
    expect(wideCell.style.display).not.toBe('none')
    const wideLabels = headerLabels(wide)
    expect(wideLabels).toHaveLength(10)
    wide.unmount()

    // 窄屏（500）：#1233 起五表账户 ID 列不再声明 hiddenBelow，任何宽度都渲染账户名称 + 账户 ID 两列，
    // 表头列数 / 顺序与宽屏一致
    installViewport(500)
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([fund()]))
    const narrow = mount(FundsTab, { props: props() })
    await flushPromises()
    expect(narrow.find('.td-funds__header .td-fund__col--account-id').exists()).toBe(true)
    expect(narrow.find('.td-funds__header .td-fund__col--account').exists()).toBe(true)
    const idCell = narrow.find('.td-fund .td-fund__col--account-id').element as HTMLElement
    expect(idCell.textContent).toBe('acc_a')
    expect(idCell.style.display).not.toBe('none')
    const nameCell = narrow.find('.td-fund .td-fund__col--account').element as HTMLElement
    expect(nameCell.style.display).not.toBe('none')
    // 表头列数与顺序和宽屏完全一致（账户名称、账户 ID 都在）
    expect(headerLabels(narrow)).toEqual(wideLabels)
    expect(headerLabels(narrow)).toContain('账户名称')
    expect(headerLabels(narrow)).toContain('账户 ID')
    narrow.unmount()
  })

  it('拖拽表头右边界改宽：松手后按「页面标识 + 列 key」写入列状态对象，重挂载后保持', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([fund()]))
    const wrapper = mount(FundsTab, { props: props() })
    await flushPromises()

    const headerCell = () => wrapper.find('.td-funds__header .td-fund__col--head')
    const headerWidth = () => Number.parseFloat((headerCell().element as HTMLElement).style.width)
    const storedState = (): Record<string, unknown> =>
      JSON.parse(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}')['trading-data:funds']

    const startWidth = headerWidth()
    expect(Number.isFinite(startWidth)).toBe(true)

    // 按下首列（日期列）右边界手柄，拖动 60px
    const resizer = wrapper.find('[data-test="td-funds-resize-date"]')
    expect(resizer.exists()).toBe(true)
    resizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 160 }))
    await nextTick()
    // 拖动中实时生效；松手才落盘（新旧两个存储键都还没写）
    expect(headerWidth()).toBe(startWidth + 60)
    expect(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY)).toBeNull()
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBeNull()

    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(headerWidth()).toBe(startWidth + 60)
    // #858：列宽并入列状态对象（与顺序 / 显隐同一份、同一版本号），不再写旧列宽键。
    // 比原来强在哪：旧断言只看旧列宽键里的一条 widths 映射；现在同时钉住新键的版本号、
    // widths 覆盖，以及同一对象里 order / visible 的长度（顺序与显隐确实同键同版本）。
    expect(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY)).toBeNull()
    expect(storedState()).toMatchObject({
      version: TABLE_COLUMN_STATE_VERSION,
      widths: { date: startWidth + 60 },
    })
    expect(storedState().order).toHaveLength(10)
    expect(storedState().visible).toHaveLength(10)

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
    expect(storedState()).toMatchObject({ widths: { date: startWidth + 76 } })
    refreshed.unmount()
  })
})

// ===== #858：资金表接入同一入口 + 同一面板（顺序 / 显隐 / 宽度 / 恢复默认端到端）=====
describe('FundsTab（#858 列状态：同一入口 + 同一面板）', () => {
  /** 声明顺序（= 默认生效顺序） */
  const DEFAULT_KEYS = [
    'date', 'account', 'accountId', 'balance', 'available',
    'frozen', 'margin', 'commission', 'withdraw', 'flow',
  ]

  /** 「可取」上移一位后的生效顺序（与「手续费」交换位置） */
  const WITHDRAW_UP_KEYS = [
    'date', 'account', 'accountId', 'balance', 'available',
    'frozen', 'margin', 'withdraw', 'commission', 'flow',
  ]

  /** 列 key → 数据行里第几个非选择列单元格（数据行按声明顺序逐列硬编码） */
  const KEY_INDEX = new Map(DEFAULT_KEYS.map((key, index) => [key, index]))

  let download: DownloadStub | null = null

  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    // 导出用例要走真 FileReader，统一真实定时器（与上方导出 describe 同口径）
    vi.useRealTimers()
    localStorage.clear()
    installViewport(1024)
  })
  afterEach(() => {
    download?.restore()
    download = null
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  /** 挂载并等首屏一行资金数据就绪 */
  async function mountLoaded(): Promise<ReturnType<typeof mount>> {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([fund()]))
    const wrapper = mount(FundsTab, { props: props() })
    await flushPromises()
    return wrapper
  }

  async function openColumnSettings(wrapper: ReturnType<typeof mount>): Promise<void> {
    await wrapper.get('[data-test="td-open-column-settings"]').trigger('click')
  }

  /** 表头当前的生效顺序（用列宽手柄的 data-test 读出列 key，与面板行顺序可比） */
  function headerColumnKeys(wrapper: ReturnType<typeof mount>): string[] {
    return wrapper.findAll('.td-funds__header [data-test^="td-funds-resize-"]')
      .map(handle => (handle.attributes('data-test') ?? '').replace('td-funds-resize-', ''))
  }

  /** 面板行当前的顺序（含隐藏列） */
  function dialogColumnKeys(): string[] {
    return bodyDom().findAll('[data-test^="td-column-row-"]')
      .map(rowEl => (rowEl.attributes('data-test') ?? '').replace('td-column-row-', ''))
  }

  /** 数据行某一列的单元格（数据行逐列硬编码，按声明顺序取第 N 个非选择列） */
  function rowCell(wrapper: ReturnType<typeof mount>, key: string) {
    const cells = wrapper.find('.td-fund').findAll('.td-fund__col')
      .filter(cell => !cell.classes().includes('td-fund__col--select'))
    return cells[KEY_INDEX.get(key)!]!
  }

  /** 数据行每个单元格的 flex order（按声明顺序） */
  function rowCellOrders(wrapper: ReturnType<typeof mount>): string[] {
    return wrapper.find('.td-fund').findAll('.td-fund__col')
      .filter(cell => !cell.classes().includes('td-fund__col--select'))
      .map(cell => (cell.element as HTMLElement).style.order)
  }

  function headerOrders(wrapper: ReturnType<typeof mount>): string[] {
    return wrapper.findAll('.td-funds__header .td-fund__col--head')
      .map(cell => (cell.element as HTMLElement).style.order)
  }

  function storedFundsState(): Record<string, unknown> {
    return JSON.parse(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}')['trading-data:funds']
  }

  it('工具条「列」按钮打开对话框：面板行 = 生效顺序的全部列（含隐藏列）', async () => {
    const wrapper = await mountLoaded()
    expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)

    await openColumnSettings(wrapper)
    expect(bodyDom().get('.ds-dialog__title').text()).toBe('列设置')
    // 面板共 10 行，行顺序 = 生效顺序（= 表头顺序）
    expect(dialogColumnKeys()).toEqual(DEFAULT_KEYS)
    expect(bodyDom().findAll('[data-test^="td-column-row-"]')).toHaveLength(10)
    expect(dialogColumnKeys()).toEqual(headerColumnKeys(wrapper))

    await bodyDom().get('[data-test="td-column-settings-close"]').trigger('click')
    expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('取消勾选「手续费」→ 表头不渲染 + 数据行 display:none；面板行仍在，勾回恢复', async () => {
    const wrapper = await mountLoaded()
    await openColumnSettings(wrapper)

    await bodyDom().get('[data-test="td-column-visible-commission"]').trigger('change')
    await nextTick()
    // 表头：该列不再渲染（金额列共用同一个 --money 类名，用列宽手柄的 data-test 识别）
    expect(wrapper.find('[data-test="td-funds-resize-commission"]').exists()).toBe(false)
    // 数据行：单元格仍在 DOM 里，只是 display:none（隐藏不删数据）
    expect((rowCell(wrapper, 'commission').element as HTMLElement).style.display).toBe('none')
    // 面板行仍在（含隐藏列），否则用户没有任何入口把它勾回来
    expect(bodyDom().find('[data-test="td-column-row-commission"]').exists()).toBe(true)
    // 一次读写：顺序（含隐藏列）与显隐在同一个状态对象里
    expect(storedFundsState()).toMatchObject({
      version: TABLE_COLUMN_STATE_VERSION,
      order: DEFAULT_KEYS,
    })
    expect(storedFundsState().visible as string[]).not.toContain('commission')

    // 勾回：表头与数据行立即恢复
    await bodyDom().get('[data-test="td-column-visible-commission"]').trigger('change')
    await nextTick()
    expect(wrapper.find('[data-test="td-funds-resize-commission"]').exists()).toBe(true)
    expect((rowCell(wrapper, 'commission').element as HTMLElement).style.display).not.toBe('none')
    wrapper.unmount()
  })

  it('上移「可取」→ 面板 / 表头 / 数据行 flex order 三处同步（隐藏列也参与排序）', async () => {
    const wrapper = await mountLoaded()
    await openColumnSettings(wrapper)

    await bodyDom().get('[data-test="td-column-up-withdraw"]').trigger('click')
    await nextTick()
    expect(dialogColumnKeys()).toEqual(WITHDRAW_UP_KEYS)
    expect(headerColumnKeys(wrapper)).toEqual(WITHDRAW_UP_KEYS)
    // 数据行 DOM 不重排（逐列硬编码），视觉顺序靠 flex order：第 i 个硬编码单元格的 order
    // 必须等于它在生效顺序里的位置（+1 给行选择列让位）
    expect(rowCellOrders(wrapper)).toEqual(
      DEFAULT_KEYS.map(key => String(WITHDRAW_UP_KEYS.indexOf(key) + 1)),
    )
    expect(headerOrders(wrapper)).toEqual(
      Array.from({ length: 10 }, (_, index) => String(index + 1)),
    )
    // 持久化的是同一份状态（顺序 / 显隐 / 宽度同键同版本）
    expect(storedFundsState()).toMatchObject({
      version: TABLE_COLUMN_STATE_VERSION,
      order: WITHDRAW_UP_KEYS,
    })

    // 下移回原位：三处一起回到默认顺序
    await bodyDom().get('[data-test="td-column-down-withdraw"]').trigger('click')
    await nextTick()
    expect(dialogColumnKeys()).toEqual(DEFAULT_KEYS)
    expect(headerColumnKeys(wrapper)).toEqual(DEFAULT_KEYS)
    wrapper.unmount()
  })

  it('导出列顺序跟随生效顺序，且隐藏列仍在导出里（恒为全列）', async () => {
    download = installDownloadStub()
    const wrapper = await mountLoaded()

    await openColumnSettings(wrapper)
    await bodyDom().get('[data-test="td-column-visible-commission"]').trigger('change')
    await bodyDom().get('[data-test="td-column-up-withdraw"]').trigger('click')
    await nextTick()

    await wrapper.find('[data-test="td-export-start"]').trigger('click')
    await flushPromises()
    expect(download.blobs).toHaveLength(1)
    const csv = await readCsvBlob(download.blobs[0]!)
    const labels = csv.replace(/^\uFEFF/, '').split('\r\n')[0]!.split(',')
    // 顺序 = 生效顺序（「可取」已上移到「手续费」之前）；恒 10 列（被隐藏的「手续费」仍在导出里）
    expect(labels).toEqual([
      '日期', '账户名称', '账户 ID', '权益', '可用', '冻结', '保证金', '可取', '手续费', '出入金',
    ])
    expect(labels).toHaveLength(10)
    wrapper.unmount()
  })

  it('恢复默认：直接执行（无二次确认）+ toast 撤销入口可回到恢复前状态', async () => {
    const wrapper = await mountLoaded()
    await openColumnSettings(wrapper)
    await bodyDom().get('[data-test="td-column-visible-commission"]').trigger('change')
    await bodyDom().get('[data-test="td-column-up-withdraw"]').trigger('click')
    await nextTick()
    // 面板行 = 生效顺序的全部列（「手续费」被勾掉但仍在面板里，「可取」已上移）
    const previousKeys = dialogColumnKeys()
    expect(previousKeys).toEqual(WITHDRAW_UP_KEYS)
    expect(wrapper.find('[data-test="td-funds-resize-commission"]').exists()).toBe(false)

    await bodyDom().get('[data-test="td-column-restore-defaults"]').trigger('click')
    await nextTick()
    // 直接执行：面板仍只有这一层对话框（没有确认弹窗），状态已回默认
    expect(bodyDom().findAll('[role="dialog"]')).toHaveLength(1)
    expect(dialogColumnKeys()).toEqual(DEFAULT_KEYS)
    expect(wrapper.find('[data-test="td-funds-resize-commission"]').exists()).toBe(true)
    expect(storedFundsState()).toMatchObject({ order: DEFAULT_KEYS, visible: DEFAULT_KEYS })

    // 以既有 toast 提供撤销入口：回执 + 动作按钮「撤销」
    const toast = useToastStore()
    expect(toast.items).toHaveLength(1)
    const item = toast.items[0]!
    expect(item.message).toBe('已恢复默认列设置')
    expect(item.action?.label).toBe('撤销')

    // 撤销 = 恢复前状态原样写回（顺序 / 显隐 / 宽度都在同一份快照里）
    toast.runAction(item.id)
    await nextTick()
    expect(dialogColumnKeys()).toEqual(previousKeys)
    expect(wrapper.find('[data-test="td-funds-resize-commission"]').exists()).toBe(false)
    expect(toast.items).toHaveLength(0)
    wrapper.unmount()
  })
})

// ===== 共享列宽引擎接入：内容自适应 / 超 640 省略 + title / 双击回自适应 / 覆盖不随新数据变化 / 选择列固定 24px =====
describe('FundsTab 共享列宽引擎（内容自适应 / 截断 title / 双击重置 / 选择列固定 24px）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    vi.useRealTimers()
    localStorage.clear()
    installViewport(1024)
  })
  afterEach(() => {
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  /** 用给定已加载行挂载并等首屏就绪 */
  async function mountWithRows(rows: TdTradingAccountRow[]): Promise<ReturnType<typeof mount>> {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse(rows))
    const wrapper = mount(FundsTab, { props: props() })
    await flushPromises()
    return wrapper
  }

  function widthOf(wrapper: ReturnType<typeof mount>, selector: string): string {
    return (wrapper.get(selector).element as HTMLElement).style.width
  }

  function storedFundsState(): Record<string, unknown> {
    return JSON.parse(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}')['trading-data:funds']
  }

  it('默认宽度按已加载行内容自适应：长 account_id 撑开「账户 ID」列，超 640 夹到 640px', async () => {
    // 40*8 + 24 = 344（表头 / 数据行同源；列类型不参与宽度）
    const forty = 'a'.repeat(40)
    const wide = await mountWithRows([fund({ account_id: forty })])
    expect(widthOf(wide, '.td-funds__header .td-fund__col--account-id')).toBe('344px')
    expect(widthOf(wide, '.td-fund .td-fund__col--account-id')).toBe('344px')
    wide.unmount()

    // 80*8 + 24 = 664 → 夹到上限 640
    const eighty = 'a'.repeat(80)
    const capped = await mountWithRows([fund({ account_id: eighty })])
    expect(widthOf(capped, '.td-funds__header .td-fund__col--account-id')).toBe('640px')
    expect(widthOf(capped, '.td-fund .td-fund__col--account-id')).toBe('640px')
    capped.unmount()
  })

  it('超 640px 单元格省略 + title 全文：截断才给 title，未截断 / 空占位行不覆盖行级 title', async () => {
    const longId = 'a'.repeat(80)
    const wrapper = await mountWithRows([fund({ account_id: longId })])
    const accountIdCell = wrapper.get('.td-fund .td-fund__col--account-id')
    expect(accountIdCell.text()).toBe(longId)
    expect(accountIdCell.attributes('title')).toBe(longId)
    // 短值列（日期 / 出入金 / 金额）未截断 → 不给多余 title
    expect(wrapper.get('.td-fund .td-fund__col--date').attributes('title')).toBeUndefined()
    expect(wrapper.get('.td-fund .td-fund__col--flow').attributes('title')).toBeUndefined()
    for (const cell of wrapper.findAll('.td-fund .td-fund__col--money')) {
      expect(cell.attributes('title')).toBeUndefined()
    }
    // 账户名称列是 TdAccountCell 自带 title（含全名），外层不重复挂
    expect(wrapper.get('.td-fund .td-fund__col--account').attributes('title'))
      .toBe(`查看账户 ${longId} 的账户 ID`)
    wrapper.unmount()

    // 40 字符恰好等于引擎截断阈值（344 - 24 = 320 = 40*8）→ 未截断，不给 title
    const fit = await mountWithRows([fund({ account_id: 'a'.repeat(40) })])
    expect(fit.get('.td-fund .td-fund__col--account-id').attributes('title')).toBeUndefined()
    fit.unmount()

    // has_data:false 占位行：行级 title 保持；单元格未截断不覆盖它
    const placeholder = await mountWithRows([fund(), emptyFund('acc_b')])
    const placeholderRow = placeholder.findAll('.td-fund')[1]!
    expect(placeholderRow.attributes('title')).toBe('该账户无资金记录')
    expect(placeholderRow.get('.td-fund__col--date').attributes('title')).toBeUndefined()
    expect(placeholderRow.get('.td-fund__col--account-id').attributes('title')).toBeUndefined()
    placeholder.unmount()
  })

  it('双击列边界：清除该列覆盖、回到自适应宽度并清空本地 widths', async () => {
    const wrapper = await mountWithRows([fund({ account_id: 'a'.repeat(40) })])
    const accountIdWidth = () => widthOf(wrapper, '.td-funds__header .td-fund__col--account-id')
    // 自适应默认宽：40 字符 → 40*8 + 24 = 344
    expect(accountIdWidth()).toBe('344px')

    // 共享手柄带覆盖范围属性（64–1200）与当前宽度
    const handle = wrapper.get('[data-test="td-funds-resize-accountId"]')
    expect(handle.attributes('aria-valuemin')).toBe('64')
    expect(handle.attributes('aria-valuemax')).toBe('1200')
    expect(handle.attributes('aria-valuenow')).toBe('344')

    // 键盘 ArrowRight 覆盖 +16 → 360 并落盘
    await handle.trigger('keydown', { key: 'ArrowRight' })
    expect(accountIdWidth()).toBe('360px')
    expect(storedFundsState().widths).toEqual({ accountId: 360 })

    // 双击同一手柄 → 清除该列覆盖、回自适应 344，widths 清空为 {}
    await wrapper.get('[data-test="td-funds-resize-accountId"]').trigger('dblclick')
    expect(accountIdWidth()).toBe('344px')
    expect(storedFundsState().widths).toEqual({})
    wrapper.unmount()
  })

  it('覆盖不随新数据变化：有覆盖的列保持覆盖值，无覆盖的列随新内容自适应', async () => {
    const wrapper = await mountWithRows([fund({ account_id: 'a'.repeat(40) })])
    expect(widthOf(wrapper, '.td-funds__header .td-fund__col--account-id')).toBe('344px')
    expect(widthOf(wrapper, '.td-funds__header .td-fund__col--account')).toBe('344px')

    // 对「账户 ID」列做键盘覆盖：344 + 16 = 360
    await wrapper.get('[data-test="td-funds-resize-accountId"]').trigger('keydown', { key: 'ArrowRight' })
    expect(widthOf(wrapper, '.td-funds__header .td-fund__col--account-id')).toBe('360px')
    expect(storedFundsState().widths).toEqual({ accountId: 360 })

    // 切交易日触发重拉，返回更长内容（80 字符 account_id）
    const longId = 'b'.repeat(80)
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse([
      fund({ account_id: longId, seq: 4 }),
    ]))
    await wrapper.setProps({ date: '20261008' })
    await flushPromises()
    expect(wrapper.get('.td-fund .td-fund__col--account-id').text()).toBe(longId)
    // 有覆盖列：宽度仍是覆盖值 360，不被新内容自适应拉宽到 640
    expect(widthOf(wrapper, '.td-funds__header .td-fund__col--account-id')).toBe('360px')
    // 无覆盖列：随新内容自适应（80*8 + 24 = 664 → 夹 640）
    expect(widthOf(wrapper, '.td-funds__header .td-fund__col--account')).toBe('640px')
    expect(storedFundsState().widths).toEqual({ accountId: 360 })
    wrapper.unmount()
  })

  it('行首选择列固定 24px：无行内宽、无拖拽手柄、不在可调列里，样式保持 flex: 0 0 24px', async () => {
    const wrapper = await mountWithRows([fund({ account_id: 'a'.repeat(80) })])
    const headerSelect = wrapper.get('.td-funds__header .td-fund__col--select')
    const rowSelect = wrapper.get('.td-fund .td-fund__col--select')
    expect((headerSelect.element as HTMLElement).style.width).toBe('')
    expect((rowSelect.element as HTMLElement).style.width).toBe('')
    expect(headerSelect.find('[data-test^="td-funds-resize-"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-funds-resize-select"]').exists()).toBe(false)
    // 表头手柄只对应 10 个可调列，选择列不在其中
    expect(wrapper.findAll('.td-funds__header [data-test^="td-funds-resize-"]')).toHaveLength(10)
    // 固定宽来自源码规则（jsdom 不注入 scoped style）
    expect(styleRuleBody('.td-fund__col--select')).toContain('flex: 0 0 24px')
    wrapper.unmount()
  })
})

// ===== #1369：行排序（共享实现 useTableRowSort + SortableColumnHeader）=====
describe('FundsTab 行排序（#1369，共享实现 useTableRowSort）', () => {
  /** 资金列声明顺序（10 个可见数据列，全部可排） */
  const FUND_KEYS = [
    'date', 'account', 'accountId', 'balance', 'available', 'frozen',
    'margin', 'commission', 'withdraw', 'flow',
  ]

  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    localStorage.clear()
    installViewport(1024)
    stubPreferences()
  })
  afterEach(() => {
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  /** 列状态远端同步端点：登录用户下挂载会订阅一次 GET，这里给一个稳定的空投影 */
  function stubPreferences(): void {
    vi.mocked(userPreferencesApi.get).mockResolvedValue({
      ok: true,
      key: 'table-column-state',
      value: null,
      version: TABLE_COLUMN_STATE_VERSION,
      updated_at: null,
    })
    vi.mocked(userPreferencesApi.put).mockResolvedValue({
      ok: true,
      key: 'table-column-state',
      value: null,
      version: TABLE_COLUMN_STATE_VERSION,
      updated_at: null,
    })
  }

  /** 登录用户：行排序本地键按 `dztrader:table-row-sort:v1:<user_id>` 分条 */
  function signInAs(id: number): void {
    useAuthStore().user = {
      id,
      username: `user${id}`,
      display_name: `User ${id}`,
      email: `user${id}@example.test`,
      role: 'user',
      status: 'online',
      created_at: '2026-01-01T00:00:00Z',
    }
  }

  async function mountFunds(
    rows: TdTradingAccountRow[],
    overrides: Record<string, unknown> = {},
  ): Promise<ReturnType<typeof mount>> {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(listResponse(rows))
    const wrapper = mount(FundsTab, { props: props(overrides) })
    await flushPromises()
    return wrapper
  }

  /** 表头数据列格（`role="columnheader"`）：由该列排序按钮反查 */
  function headerCellOf(wrapper: ReturnType<typeof mount>, key: string): HTMLElement {
    const button = wrapper.get(`[data-test="td-funds-sort-${key}"]`).element
    const cell = button.closest('[role="columnheader"]')
    expect(cell, `缺少 ${key} 的列头`).not.toBeNull()
    return cell as HTMLElement
  }

  function headerWidthOf(wrapper: ReturnType<typeof mount>, key: string): string {
    return headerCellOf(wrapper, key).style.width
  }

  function indicatorOf(wrapper: ReturnType<typeof mount>, key: string): string {
    return wrapper.get(`[data-test="td-funds-sort-${key}"] .ds-sort-header__indicator`).text()
  }

  async function clickSort(wrapper: ReturnType<typeof mount>, key: string): Promise<void> {
    await wrapper.get(`[data-test="td-funds-sort-${key}"]`).trigger('click')
  }

  /** 当前渲染行序（资金行业务键 = account_id） */
  function rowAccounts(wrapper: ReturnType<typeof mount>): string[] {
    return wrapper.findAll('.td-fund').map(row => row.attributes('data-account-id') ?? '')
  }

  /** 表头当前的生效顺序（用列宽手柄的 data-test 读出列 key） */
  function headerKeys(wrapper: ReturnType<typeof mount>): string[] {
    return wrapper.findAll('.td-funds__header [data-test^="td-funds-resize-"]')
      .map(handle => (handle.attributes('data-test') ?? '').replace('td-funds-resize-', ''))
  }

  /** 列状态存储里资金表的那一条 */
  function storedFundsColumnState(): Record<string, unknown> | undefined {
    const map = JSON.parse(
      localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}',
    ) as Record<string, Record<string, unknown>>
    return map['trading-data:funds']
  }

  it('表头结构：10 个数据列都有共享排序按钮、role=columnheader 且 aria-sort=none；行首选择列无排序入口、无 aria-sort', async () => {
    const wrapper = await mountFunds([fund()])
    const header = wrapper.get('.td-funds__header')
    expect(header.attributes('role')).toBe('row')
    // ARIA table 上下文完整：table > row(rowgroup) > cell/columnheader（aria-sort 需合法父级）
    expect(wrapper.get('.td-funds__grid').attributes('role')).toBe('table')
    expect(wrapper.get('.td-funds__body').attributes('role')).toBe('rowgroup')

    // 行首选择列是工具列：有 role=columnheader，但不可排（无 aria-sort、无排序按钮）
    const select = header.get('.td-fund__col--select')
    expect(select.attributes('role')).toBe('columnheader')
    expect(select.attributes('aria-sort')).toBeUndefined()
    expect(select.find('.ds-sort-header').exists()).toBe(false)
    expect(select.findAll('button')).toHaveLength(0)

    const columns: ReadonlyArray<readonly [string, string]> = [
      ['date', '日期'],
      ['account', '账户名称'],
      ['accountId', '账户 ID'],
      ['balance', '权益'],
      ['available', '可用'],
      ['frozen', '冻结'],
      ['margin', '保证金'],
      ['commission', '手续费'],
      ['withdraw', '可取'],
      ['flow', '出入金'],
    ]
    const dataHeaders = header.findAll('.td-fund__col--head')
    expect(dataHeaders).toHaveLength(columns.length)
    for (const [index, [key, label]] of columns.entries()) {
      const cell = dataHeaders[index]!
      expect(cell.attributes('role')).toBe('columnheader')
      expect(cell.attributes('aria-sort')).toBe('none')
      const sortButton = cell.get(`[data-test="td-funds-sort-${key}"]`)
      expect(sortButton.element.tagName).toBe('BUTTON')
      expect(sortButton.classes()).toContain('ds-sort-header')
      expect(sortButton.attributes('type')).toBe('button')
      expect(sortButton.attributes('title')).toBe('点击排序：升序 → 降序 → 默认')
      expect(sortButton.get('.ds-sort-header__label').text()).toBe(label)
      expect(sortButton.get('.ds-sort-header__indicator').text()).toBe('')
      // 列宽手柄与排序按钮同级：手柄不在按钮内，二者直接挂在列头格下
      const resizer = cell.get(`[data-test="td-funds-resize-${key}"]`)
      expect(resizer.classes()).toContain('ds-col-resizer')
      expect(sortButton.find('.ds-col-resizer').exists()).toBe(false)
      expect(sortButton.element.parentElement).toBe(cell.element)
      expect(resizer.element.parentElement).toBe(cell.element)
    }
    // 整个表头只有 10 个排序按钮（选择列没有）
    expect(header.findAll('button.ds-sort-header')).toHaveLength(10)
    // 数据行 / 单元格同样补齐 table 语义；账户名称单元格的 cell 容器不吞掉 TdAccountCell 的按钮语义
    const dataRows = wrapper.findAll('.td-fund')
    expect(dataRows.length).toBeGreaterThan(0)
    for (const row of dataRows) {
      expect(row.attributes('role')).toBe('row')
      expect(row.findAll('[role="cell"]')).toHaveLength(11)
      const accountWrap = row.get('.td-fund__cell-role')
      expect(accountWrap.attributes('role')).toBe('cell')
      expect(accountWrap.get('button.td-account-cell').attributes('role')).toBeUndefined()
      expect(accountWrap.get('.td-fund__col--account').element).toBe(
        accountWrap.get('button.td-account-cell').element)
    }
    wrapper.unmount()
  })

  it('三态循环：升序 → 降序 → 取消回默认行序；指示器与 aria-sort 同步；切另一列从升序开始且前序列回 none', async () => {
    const wrapper = await mountFunds([
      fund({ account_id: 'acc_a', balance: 500, seq: 1 }),
      fund({ account_id: 'acc_b', balance: 1000, seq: 2 }),
      fund({ account_id: 'acc_c', balance: 900, seq: 3 }),
    ])
    // 默认行序 = 服务端返回顺序：acc_a、acc_b、acc_c
    expect(rowAccounts(wrapper)).toEqual(['acc_a', 'acc_b', 'acc_c'])
    expect(headerCellOf(wrapper, 'balance').getAttribute('aria-sort')).toBe('none')
    expect(indicatorOf(wrapper, 'balance')).toBe('')

    // 第一次点击：权益数值升序（500 → 900 → 1,000），▲
    await clickSort(wrapper, 'balance')
    expect(headerCellOf(wrapper, 'balance').getAttribute('aria-sort')).toBe('ascending')
    expect(indicatorOf(wrapper, 'balance')).toBe('▲')
    expect(rowAccounts(wrapper)).toEqual(['acc_a', 'acc_c', 'acc_b'])
    expect(headerCellOf(wrapper, 'accountId').getAttribute('aria-sort')).toBe('none')

    // 第二次点击：降序（1,000 → 900 → 500），▼
    await clickSort(wrapper, 'balance')
    expect(headerCellOf(wrapper, 'balance').getAttribute('aria-sort')).toBe('descending')
    expect(indicatorOf(wrapper, 'balance')).toBe('▼')
    expect(rowAccounts(wrapper)).toEqual(['acc_b', 'acc_c', 'acc_a'])

    // 第三次点击：取消回默认行序，指示器清空、aria-sort 回 none
    await clickSort(wrapper, 'balance')
    expect(headerCellOf(wrapper, 'balance').getAttribute('aria-sort')).toBe('none')
    expect(indicatorOf(wrapper, 'balance')).toBe('')
    expect(rowAccounts(wrapper)).toEqual(['acc_a', 'acc_b', 'acc_c'])

    // 点另一列（账户 ID）：从该列升序开始；原排序列回 none 且指示器清空
    await clickSort(wrapper, 'balance')
    await clickSort(wrapper, 'accountId')
    expect(headerCellOf(wrapper, 'accountId').getAttribute('aria-sort')).toBe('ascending')
    expect(indicatorOf(wrapper, 'accountId')).toBe('▲')
    expect(headerCellOf(wrapper, 'balance').getAttribute('aria-sort')).toBe('none')
    expect(indicatorOf(wrapper, 'balance')).toBe('')
    expect(rowAccounts(wrapper)).toEqual(['acc_a', 'acc_b', 'acc_c'])
    wrapper.unmount()
  })

  it('点击区与列宽手柄分离：点排序按钮不改列宽/不触发拖拽；在手柄上 mousedown/click 不改排序', async () => {
    const wrapper = await mountFunds([
      fund({ account_id: 'acc_a', date: '20261009', balance: 500, seq: 1 }),
      fund({ account_id: 'acc_b', date: '20261001', balance: 900, seq: 2 }),
    ])
    const widthBefore = headerWidthOf(wrapper, 'date')
    expect(widthBefore).toMatch(/^\d+px$/)
    expect(rowAccounts(wrapper)).toEqual(['acc_a', 'acc_b'])

    // 点日期列排序按钮：只排序，宽度不变、不进入拖拽态、不写列状态存储
    await clickSort(wrapper, 'date')
    expect(headerCellOf(wrapper, 'date').getAttribute('aria-sort')).toBe('ascending')
    expect(rowAccounts(wrapper)).toEqual(['acc_b', 'acc_a'])
    expect(headerWidthOf(wrapper, 'date')).toBe(widthBefore)
    expect(wrapper.classes()).not.toContain('td-funds--resizing')
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBeNull()

    // 在列宽手柄上 mousedown / click：不触发排序（aria-sort 与行序不变、宽度不变）
    const resizer = wrapper.get('[data-test="td-funds-resize-date"]')
    resizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 200, button: 0, bubbles: true }))
    resizer.element.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    window.dispatchEvent(new MouseEvent('mouseup'))
    await nextTick()
    expect(headerCellOf(wrapper, 'date').getAttribute('aria-sort')).toBe('ascending')
    expect(indicatorOf(wrapper, 'date')).toBe('▲')
    expect(rowAccounts(wrapper)).toEqual(['acc_b', 'acc_a'])
    expect(headerWidthOf(wrapper, 'date')).toBe(widthBefore)
    wrapper.unmount()
  })

  it('金额按数值而非显示字符串：balance 900 在 1,000.00 之前；六个金额列分别取对应行内字段（withdraw 取 withdraw_quota）', async () => {
    const wrapper = await mountFunds([
      fund({
        account_id: 'acc_a', balance: 1000, available: 300, frozen: 20,
        margin: 500, commission: 3, withdraw_quota: 2000, seq: 1,
      }),
      fund({
        account_id: 'acc_b', balance: 900, available: 100, frozen: 30,
        margin: 400, commission: 1, withdraw_quota: 100, seq: 2,
      }),
      fund({
        account_id: 'acc_c', balance: 100, available: 200, frozen: 10,
        margin: 600, commission: 2, withdraw_quota: 900, seq: 3,
      }),
    ])
    await clickSort(wrapper, 'balance')
    expect(rowAccounts(wrapper)).toEqual(['acc_c', 'acc_b', 'acc_a'])
    // 显示文本：'1,000.00' 的字符串序在 '900.00' 前，数值序才是 100 → 900 → 1000
    expect(wrapper.findAll('.td-fund').map(row => row.findAll('.td-fund__col--money')[0]!.text()))
      .toEqual(['100.00', '900.00', '1,000.00'])
    await clickSort(wrapper, 'balance')
    expect(rowAccounts(wrapper)).toEqual(['acc_a', 'acc_b', 'acc_c'])

    const amountCases: ReadonlyArray<readonly [string, readonly string[]]> = [
      ['available', ['acc_b', 'acc_c', 'acc_a']], // 100 → 200 → 300
      ['frozen', ['acc_c', 'acc_a', 'acc_b']], // 10 → 20 → 30
      ['margin', ['acc_b', 'acc_a', 'acc_c']], // 400 → 500 → 600
      ['commission', ['acc_b', 'acc_c', 'acc_a']], // 1 → 2 → 3
      ['withdraw', ['acc_b', 'acc_c', 'acc_a']], // withdraw_quota：100 → 900 → 2000（不是 withdraw=0）
    ]
    for (const [key, expected] of amountCases) {
      await clickSort(wrapper, key)
      expect(rowAccounts(wrapper), key).toEqual([...expected])
      expect(headerCellOf(wrapper, key).getAttribute('aria-sort')).toBe('ascending')
    }
    wrapper.unmount()
  })

  it('空值最小：has_data:false / null 的金额、日期、出入金按空值（升序最前、降序最后）；flow 按显示文本', async () => {
    const wrapper = await mountFunds([
      fund({
        account_id: 'acc_a', date: SELECTED_DAY, balance: 900,
        deposit: 10000, withdraw: 0, seq: 1,
      }),
      emptyFund('acc_b'),
      fund({
        account_id: 'acc_c', date: null, balance: null,
        deposit: 100, withdraw: 0, seq: 3,
      }),
    ])
    // 默认行序 = 服务端返回顺序
    expect(rowAccounts(wrapper)).toEqual(['acc_a', 'acc_b', 'acc_c'])

    // 权益：acc_b（has_data:false → null）、acc_c（has_data:true 但字段 null）都按空值；
    // 空值同值按 tie-break account_id 升序（acc_b < acc_c）
    await clickSort(wrapper, 'balance')
    expect(rowAccounts(wrapper)).toEqual(['acc_b', 'acc_c', 'acc_a'])
    expect(wrapper.findAll('.td-fund').map(row => row.findAll('.td-fund__col--money')[0]!.text()))
      .toEqual(['—', '—', '900.00'])
    await clickSort(wrapper, 'balance')
    expect(rowAccounts(wrapper)).toEqual(['acc_a', 'acc_b', 'acc_c'])

    // 日期：has_data:false / date:null 按空值；降序空值最后
    await clickSort(wrapper, 'date')
    expect(rowAccounts(wrapper)).toEqual(['acc_b', 'acc_c', 'acc_a'])
    expect(wrapper.findAll('.td-fund .td-fund__col--date').map(cell => cell.text()))
      .toEqual(['—', '—', '2026-10-09'])
    await clickSort(wrapper, 'date')
    expect(rowAccounts(wrapper)).toEqual(['acc_a', 'acc_b', 'acc_c'])

    // 出入金：按显示文本 `入 +{deposit} / 出 -{withdraw}` 排序；无记录行空值最前
    // '入 +10,000.00 / 出 -0' < '入 +100.00 / 出 -0'（',' U+002C < '0' U+0030）——与 deposit 数值序相反
    await clickSort(wrapper, 'flow')
    expect(rowAccounts(wrapper)).toEqual(['acc_b', 'acc_a', 'acc_c'])
    expect(wrapper.findAll('.td-fund .td-fund__col--flow').map(cell => cell.text())).toEqual([
      '—',
      '入 +10,000.00 / 出 -0',
      '入 +100.00 / 出 -0',
    ])
    await clickSort(wrapper, 'flow')
    expect(rowAccounts(wrapper)).toEqual(['acc_c', 'acc_a', 'acc_b'])
    wrapper.unmount()
  })

  it('账户名称列按展示文本排序（accountMeta 名称，空名回落 account_id；码点序）；账户 ID 列按原值', async () => {
    const accountMeta = [
      meta({ account_id: 'acc_a', account_name: '甲账户' }),
      meta({ account_id: 'acc_b', account_name: '乙账户' }),
      meta({ account_id: 'acc_c', account_name: '' }),
    ]
    const wrapper = await mountFunds([
      fund({ account_id: 'acc_a', seq: 1 }),
      fund({ account_id: 'acc_b', seq: 2 }),
      fund({ account_id: 'acc_c', seq: 3 }),
    ], { accountMeta, accountOptions: ['acc_a', 'acc_b', 'acc_c'] })
    expect(rowAccounts(wrapper)).toEqual(['acc_a', 'acc_b', 'acc_c'])
    await clickSort(wrapper, 'account')
    // 展示名码点序：'acc_c'(U+0061) < '乙账户'(U+4E59) < '甲账户'(U+7532)
    expect(rowAccounts(wrapper)).toEqual(['acc_c', 'acc_b', 'acc_a'])
    expect(wrapper.findAll('.td-fund .td-fund__col--account').map(cell => cell.text()))
      .toEqual(['acc_c', '乙账户', '甲账户'])
    await clickSort(wrapper, 'account')
    expect(rowAccounts(wrapper)).toEqual(['acc_a', 'acc_b', 'acc_c'])
    // 账户 ID 列按行内原值（与展示名序不同）
    await clickSort(wrapper, 'accountId')
    expect(rowAccounts(wrapper)).toEqual(['acc_a', 'acc_b', 'acc_c'])
    await clickSort(wrapper, 'accountId')
    expect(rowAccounts(wrapper)).toEqual(['acc_c', 'acc_b', 'acc_a'])
    wrapper.unmount()
  })

  it('稳定 tie-break 恒升序：同值行按 account_id 升序（升序/降序一致）', async () => {
    const wrapper = await mountFunds([
      fund({ account_id: 'acc_a', balance: 100, seq: 1 }),
      fund({ account_id: 'acc_b', balance: 100, seq: 2 }),
      fund({ account_id: 'acc_c', balance: 200, seq: 3 }),
      fund({ account_id: 'acc_d', balance: 100, seq: 4 }),
    ])
    await clickSort(wrapper, 'balance')
    expect(rowAccounts(wrapper)).toEqual(['acc_a', 'acc_b', 'acc_d', 'acc_c'])
    await clickSort(wrapper, 'balance')
    // 降序：200 在前；同值 100 的分组仍按 tie-break account_id 升序（不反转）
    expect(rowAccounts(wrapper)).toEqual(['acc_c', 'acc_a', 'acc_b', 'acc_d'])
    wrapper.unmount()
  })

  it('持久化：登录用户按 dztrader:table-row-sort:v1:<user_id> 记录；重挂载恢复排序/行序/指示器/aria-sort', async () => {
    signInAs(7)
    const rows = [
      fund({ account_id: 'acc_a', balance: 500, seq: 1 }),
      fund({ account_id: 'acc_b', balance: 1000, seq: 2 }),
      fund({ account_id: 'acc_c', balance: 900, seq: 3 }),
    ]
    const first = await mountFunds(rows)
    await clickSort(first, 'balance')
    expect(headerCellOf(first, 'balance').getAttribute('aria-sort')).toBe('ascending')
    expect(indicatorOf(first, 'balance')).toBe('▲')
    expect(rowAccounts(first)).toEqual(['acc_a', 'acc_c', 'acc_b'])
    expect(localStorage.getItem(`${ROW_SORT_STORAGE_KEY}:7`)).toBe(
      '{"trading-data:funds":{"key":"balance","dir":"asc"}}')
    expect(localStorage.getItem(ROW_SORT_STORAGE_KEY)).toBeNull()
    // 排序不写列状态存储
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBeNull()
    expect(localStorage.getItem(`${TABLE_COLUMN_STATE_STORAGE_KEY}:7`)).toBeNull()
    first.unmount()

    // 重新挂载（刷新 / 重开页面等价）：恢复排序列、方向、行序、指示器与 aria-sort
    const second = await mountFunds(rows)
    expect(headerCellOf(second, 'balance').getAttribute('aria-sort')).toBe('ascending')
    expect(indicatorOf(second, 'balance')).toBe('▲')
    expect(rowAccounts(second)).toEqual(['acc_a', 'acc_c', 'acc_b'])
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBeNull()
    expect(localStorage.getItem(`${TABLE_COLUMN_STATE_STORAGE_KEY}:7`)).toBeNull()
    second.unmount()
  })

  it('匿名持久化到无后缀键；trading-data:positions 与 trading-data:funds 互不串台；换用户读不到上一用户排序', async () => {
    // 预置另一个页面（持仓）的匿名排序：资金表读取时不得串台
    localStorage.setItem(ROW_SORT_STORAGE_KEY, JSON.stringify({
      'trading-data:positions': { key: 'volume', dir: 'desc' },
    }))
    const rows = [
      fund({ account_id: 'acc_a', balance: 500, seq: 1 }),
      fund({ account_id: 'acc_b', balance: 1000, seq: 2 }),
      fund({ account_id: 'acc_c', balance: 900, seq: 3 }),
    ]
    const anonymous = await mountFunds(rows)
    expect(headerCellOf(anonymous, 'balance').getAttribute('aria-sort')).toBe('none')
    expect(rowAccounts(anonymous)).toEqual(['acc_a', 'acc_b', 'acc_c'])
    await clickSort(anonymous, 'balance')
    expect(rowAccounts(anonymous)).toEqual(['acc_a', 'acc_c', 'acc_b'])
    expect(JSON.parse(localStorage.getItem(ROW_SORT_STORAGE_KEY)!)).toEqual({
      'trading-data:positions': { key: 'volume', dir: 'desc' },
      'trading-data:funds': { key: 'balance', dir: 'asc' },
    })
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBeNull()
    anonymous.unmount()

    // 登录用户 7：读不到匿名排序（按用户命名空间分条），回默认行序
    signInAs(7)
    const user7 = await mountFunds(rows)
    expect(headerCellOf(user7, 'balance').getAttribute('aria-sort')).toBe('none')
    expect(rowAccounts(user7)).toEqual(['acc_a', 'acc_b', 'acc_c'])
    await clickSort(user7, 'balance')
    expect(localStorage.getItem(`${ROW_SORT_STORAGE_KEY}:7`)).toBe(
      '{"trading-data:funds":{"key":"balance","dir":"asc"}}')
    user7.unmount()

    // 换用户 8：读不到用户 7 的排序；用户 7 与匿名存储保持原样
    signInAs(8)
    const user8 = await mountFunds(rows)
    expect(headerCellOf(user8, 'balance').getAttribute('aria-sort')).toBe('none')
    expect(indicatorOf(user8, 'balance')).toBe('')
    expect(rowAccounts(user8)).toEqual(['acc_a', 'acc_b', 'acc_c'])
    expect(localStorage.getItem(`${ROW_SORT_STORAGE_KEY}:8`)).toBeNull()
    expect(localStorage.getItem(`${ROW_SORT_STORAGE_KEY}:7`)).toBe(
      '{"trading-data:funds":{"key":"balance","dir":"asc"}}')
    expect(JSON.parse(localStorage.getItem(ROW_SORT_STORAGE_KEY)!)).toEqual({
      'trading-data:positions': { key: 'volume', dir: 'desc' },
      'trading-data:funds': { key: 'balance', dir: 'asc' },
    })
    user8.unmount()
  })

  it('未排序默认行序 = 服务端返回顺序；排序只改行序：列顺序/显隐/列宽与列状态对象完全不变，取消回默认', async () => {
    const seedOrder = [
      'date', 'account', 'accountId', 'balance', 'available', 'frozen',
      'margin', 'flow', 'withdraw', 'commission',
    ]
    const seedVisible = seedOrder.filter(key => key !== 'commission')
    const rawBefore = JSON.stringify({
      'trading-data:funds': {
        version: TABLE_COLUMN_STATE_VERSION,
        order: seedOrder,
        visible: seedVisible,
        widths: { balance: 200, flow: 120 },
      },
    })
    localStorage.setItem(TABLE_COLUMN_STATE_STORAGE_KEY, rawBefore)

    const wrapper = await mountFunds([
      fund({ account_id: 'acc_c', balance: 900, seq: 1 }),
      fund({ account_id: 'acc_a', balance: 100, seq: 2 }),
      fund({ account_id: 'acc_b', balance: 500, seq: 3 }),
    ])
    // 默认行序 = 服务端返回顺序（不是按 account_id / balance 预先排好的）；
    // 表头按已存列状态（手续费隐藏、出入金在可取前）
    expect(rowAccounts(wrapper)).toEqual(['acc_c', 'acc_a', 'acc_b'])
    expect(headerKeys(wrapper)).toEqual(seedVisible)
    expect(headerWidthOf(wrapper, 'balance')).toBe('200px')
    expect(headerWidthOf(wrapper, 'flow')).toBe('120px')
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBe(rawBefore)

    // 按权益升序：只改行序；表头列顺序 / 每列宽度 / 列状态存储原样不动
    await clickSort(wrapper, 'balance')
    expect(rowAccounts(wrapper)).toEqual(['acc_a', 'acc_b', 'acc_c'])
    expect(headerKeys(wrapper)).toEqual(seedVisible)
    expect(headerWidthOf(wrapper, 'balance')).toBe('200px')
    expect(headerWidthOf(wrapper, 'flow')).toBe('120px')
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBe(rawBefore)

    // 降序 → 取消排序：回默认行序；列状态仍不被排序触碰
    await clickSort(wrapper, 'balance')
    expect(rowAccounts(wrapper)).toEqual(['acc_c', 'acc_b', 'acc_a'])
    await clickSort(wrapper, 'balance')
    expect(rowAccounts(wrapper)).toEqual(['acc_c', 'acc_a', 'acc_b'])
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBe(rawBefore)
    expect(Object.keys(JSON.parse(rawBefore)['trading-data:funds']).sort()).toEqual([
      'order', 'version', 'visible', 'widths',
    ])
    wrapper.unmount()
  })

  it('列定制兼容：隐藏当前排序列后排序状态保留且行序仍按该列；调整列顺序不污染排序；列状态对象无排序字段', async () => {
    const sortedOrder = ['acc_a', 'acc_c', 'acc_b']
    const wrapper = await mountFunds([
      fund({ account_id: 'acc_a', balance: 500, seq: 1 }),
      fund({ account_id: 'acc_b', balance: 1000, seq: 2 }),
      fund({ account_id: 'acc_c', balance: 900, seq: 3 }),
    ])
    await clickSort(wrapper, 'balance')
    expect(rowAccounts(wrapper)).toEqual(sortedOrder)

    // 通过列设置隐藏当前排序列 balance：表头排序入口随列消失，但排序状态保留、行序不变
    await wrapper.get('[data-test="td-open-column-settings"]').trigger('click')
    await bodyDom().get('[data-test="td-column-visible-balance"]').trigger('change')
    await nextTick()
    expect(wrapper.find('[data-test="td-funds-sort-balance"]').exists()).toBe(false)
    expect(headerKeys(wrapper)).not.toContain('balance')
    expect(rowAccounts(wrapper)).toEqual(sortedOrder)
    expect(storedFundsColumnState()).toMatchObject({
      version: TABLE_COLUMN_STATE_VERSION,
      order: FUND_KEYS,
    })
    expect(storedFundsColumnState()!.visible).not.toContain('balance')

    // 勾回 balance：列头排序状态（指示器 + aria-sort）恢复，行序仍按 balance
    await bodyDom().get('[data-test="td-column-visible-balance"]').trigger('change')
    await nextTick()
    expect(headerCellOf(wrapper, 'balance').getAttribute('aria-sort')).toBe('ascending')
    expect(indicatorOf(wrapper, 'balance')).toBe('▲')
    expect(rowAccounts(wrapper)).toEqual(sortedOrder)

    // 调整列顺序（可取上移）：不影响排序与行序
    await bodyDom().get('[data-test="td-column-up-withdraw"]').trigger('click')
    await nextTick()
    expect(rowAccounts(wrapper)).toEqual(sortedOrder)
    expect(headerCellOf(wrapper, 'balance').getAttribute('aria-sort')).toBe('ascending')
    // 列状态对象仍只有列定制四字段（排序不写列状态、不污染对象）
    const stored = storedFundsColumnState()!
    expect(Object.keys(stored).sort()).toEqual(['order', 'version', 'visible', 'widths'])
    expect(stored).not.toHaveProperty('sort')
    expect(stored).not.toHaveProperty('sortKey')
    await bodyDom().get('[data-test="td-column-settings-close"]').trigger('click')
    wrapper.unmount()
  })

  it('拖拽 / 重置列宽不改变排序：aria-sort、指示器与行序保持不变', async () => {
    const wrapper = await mountFunds([
      fund({ account_id: 'acc_a', balance: 1000, seq: 1 }),
      fund({ account_id: 'acc_b', balance: 500, seq: 2 }),
    ])
    await clickSort(wrapper, 'balance')
    expect(rowAccounts(wrapper)).toEqual(['acc_b', 'acc_a'])

    const widthBefore = Number.parseFloat(headerWidthOf(wrapper, 'date'))
    const resizer = wrapper.get('[data-test="td-funds-resize-date"]')
    resizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 160 }))
    await nextTick()
    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(Number.parseFloat(headerWidthOf(wrapper, 'date'))).toBe(widthBefore + 60)
    expect(rowAccounts(wrapper)).toEqual(['acc_b', 'acc_a'])
    expect(headerCellOf(wrapper, 'balance').getAttribute('aria-sort')).toBe('ascending')
    expect(indicatorOf(wrapper, 'balance')).toBe('▲')

    await wrapper.get('[data-test="td-funds-resize-date"]').trigger('dblclick')
    expect(rowAccounts(wrapper)).toEqual(['acc_b', 'acc_a'])
    expect(headerCellOf(wrapper, 'balance').getAttribute('aria-sort')).toBe('ascending')
    expect(indicatorOf(wrapper, 'balance')).toBe('▲')
    wrapper.unmount()
  })
})
