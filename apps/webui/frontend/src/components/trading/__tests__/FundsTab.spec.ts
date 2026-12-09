import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import FundsTab from '../FundsTab.vue'
import { tdApi } from '@/api/td'
import type { TdHistoryAccountEntry } from '@/api/td'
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
    expect(wrapper.text()).toContain('交易日 2026-10-09')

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

    // 每账户一行：展示名回落 accountMeta（account_name 空则 account_id）
    expect(rows[1].find('.td-fund__col--account').text()).toBe('乙账户')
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
    expect(wrapper.text()).toContain('交易日 2026-10-08')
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
