import { describe, it, expect, beforeEach, afterEach, vi } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { nextTick } from 'vue'
import { createPinia, setActivePinia } from 'pinia'
import TradingDataView from '../TradingDataView.vue'
import { __resetTdStatsSchedulerForTests } from '@/stores/tdStats'
import { __resetTdBatchSchedulerForTests } from '@/stores/tdTrades'
import { installViewport } from '@/test-utils/viewportStub'
import { tdApi } from '@/api/td'
import { runDataRecovery } from '@/composables/dataRecovery'

// #737：交易数据页首先是**历史查询入口**——先拉「有数据的交易日」与「交易库中出现过的账户」，
// 默认选最近一个交易日，再把 date/accountOptions 下发给各 tab（tab 内部走 REST 直查）。
// #738 追加「持仓」「资金」两个 tab（资金 tab 还需要 today = 当前交易日来门控「刷新资金」）。
// #739 追加第 5 个 tab「结算单」（tab 内自带单账户下拉，页面只下发 date/accountOptions/accountMeta）。
// #935 追加第 6 个 tab「转账流水」（纯 REST 直查 + 游标分页）。
// 子 tab 各自有独立测试（OrdersTab.spec.ts / TradesTab.spec.ts / PositionsTab.spec.ts /
// FundsTab.spec.ts / SettlementTab.spec.ts / TransfersTab.spec.ts 覆盖各自列表），这里只验证页壳
// bootstrap、交易日选择器、统计条门控与 tab 结构。
// 断言用面板的内联 display 而非 VTU 的 isVisible：jsdom 无布局，isVisible 依赖 offsetWidth
// 回退，跨用例不稳定。
const stubs = {
  OrdersTab: {
    props: ['date', 'accountOptions', 'accountMeta'],
    template: '<div class="orders-tab-stub" :data-date="date">委托面板</div>',
  },
  TradesTab: {
    props: ['date', 'accountOptions', 'accountMeta'],
    template: '<div class="trades-tab-stub" :data-date="date">成交面板</div>',
  },
  PositionsTab: {
    props: ['date', 'accountOptions', 'accountMeta', 'today'],
    template: `<div class="positions-tab-stub" :data-date="date" :data-today="today ?? ''">持仓面板</div>`,
  },
  FundsTab: {
    props: ['date', 'accountOptions', 'accountMeta', 'today'],
    template: `<div class="funds-tab-stub" :data-date="date" :data-today="today ?? ''">资金面板</div>`,
  },
  SettlementTab: {
    props: ['date', 'accountOptions', 'accountMeta', 'today'],
    template: `<div class="settlements-tab-stub" :data-date="date">结算单面板</div>`,
  },
  TransfersTab: {
    props: ['date', 'accountOptions', 'accountMeta', 'today'],
    template: `<div class="transfers-tab-stub" :data-date="date">转账流水面板</div>`,
  },
}

// 统计条挂载即拉 REST 基线（#247）；页面同时拉历史端点与账户注册表（ADR 0056 决策 9）。
vi.mock('@/api/td', () => ({
  tdApi: {
    getStats: vi.fn(),
    getOrders: vi.fn(),
    getTrades: vi.fn(),
    getPositions: vi.fn(),
    getTradingAccounts: vi.fn(),
    refreshAllTradingAccounts: vi.fn(),
    getSettlementStatement: vi.fn(),
    getTransfers: vi.fn(),
    listAccounts: vi.fn(),
    getHistoryDays: vi.fn(),
    getHistoryAccounts: vi.fn(),
  },
}))

/** 面板在当前 tab 下是否显示（v-show 以内联 display:none 隐藏） */
function panelVisible(wrapper: ReturnType<typeof mount>, stubSelector: string): boolean {
  const panel = wrapper.find(stubSelector).element.closest('.trading-data-view__panel')
  expect(panel, `找不到 ${stubSelector} 所在面板`).toBeTruthy()
  return panel!.getAttribute('style')?.includes('display: none') !== true
}

/** 某个选择器在页壳直接子节点中的位置（用于断言统计条在 tab 栏上方） */
function childIndex(wrapper: ReturnType<typeof mount>, selector: string): number {
  const root = wrapper.element as HTMLElement
  const target = root.querySelector(selector)
  expect(target, `找不到 ${selector}`).toBeTruthy()
  return [...root.children].indexOf(target as Element)
}

/** 默认 mock：两个历史交易日（降序）+ 一个历史账户 + 当前交易日 = 最近一天 */
function mockHistoryReady(): void {
  vi.mocked(tdApi.getHistoryDays).mockResolvedValue({
    available: true,
    trading_day: '20261009',
    days: ['20261009', '20261008'],
  })
  vi.mocked(tdApi.getHistoryAccounts).mockResolvedValue({
    available: true,
    accounts: [
      { account_id: 'acc_a', account_name: '主账户', deleted: false },
      { account_id: 'acc_gone', account_name: '', deleted: true },
    ],
  })
}

/** 打开交易日下拉并点第 index 个选项（0 基，days 降序） */
async function selectDay(wrapper: ReturnType<typeof mount>, index: number): Promise<void> {
  await wrapper.find('#td-trading-day-select').trigger('click')
  const items = wrapper.findAll('.ds-dropdown__item')
  expect(items.length, '交易日选项数').toBeGreaterThan(index)
  await items[index].trigger('click')
  await flushPromises()
}

describe('TradingDataView（#246/#247/#248/#737 交易数据页壳 + 历史直查）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    __resetTdStatsSchedulerForTests()
    __resetTdBatchSchedulerForTests()
    vi.useFakeTimers()
    vi.resetAllMocks()
    mockHistoryReady()
    // #858：真实 tab 在 setup 期经 useBreakpoint 读 matchMedia（jsdom 没有该 API）——
    // 「挂真实成交列表组件」那条用例不 stub TradesTab，必须装视口桩。
    installViewport(1024)
    vi.mocked(tdApi.getStats).mockResolvedValue({
      available: true as const,
      trading_day: '20261009',
      online_accounts: ['acc_a'],
      stats: { total_orders: 1240, total_volume: 2480, unfilled_orders: 12, unfilled_volume: 21 },
    })
    vi.mocked(tdApi.getTrades).mockResolvedValue({
      available: true as const,
      trading_day: '20261009',
      online_accounts: ['acc_a'],
      items: [],
      next_cursor: null,
    })
    vi.mocked(tdApi.getTransfers).mockResolvedValue({
      available: true as const,
      trading_day: '20261009',
      online_accounts: ['acc_a'],
      items: [],
      next_cursor: null,
    })
    vi.mocked(tdApi.listAccounts).mockResolvedValue({ available: true, accounts: [] })
  })
  afterEach(() => {
    vi.useRealTimers()
    __resetTdStatsSchedulerForTests()
    __resetTdBatchSchedulerForTests()
    vi.unstubAllGlobals()
  })

  it('挂载时并行拉历史交易日、历史账户与账户注册表（ADR 0056 决策 9）', async () => {
    const wrapper = mount(TradingDataView, { global: { stubs } })
    await flushPromises()

    expect(tdApi.getHistoryDays).toHaveBeenCalledTimes(1)
    expect(tdApi.getHistoryAccounts).toHaveBeenCalledTimes(1)
    expect(tdApi.listAccounts).toHaveBeenCalledTimes(1)
    wrapper.unmount()
  })

  it('渲染页头「交易数据」与委托/成交/持仓/资金/结算单/转账流水六个 tab（默认选中委托）', async () => {
    const wrapper = mount(TradingDataView, { global: { stubs } })
    await flushPromises()

    expect(wrapper.find('h1').text()).toBe('交易数据')
    expect(wrapper.find('[data-test="td-tab-orders"]').text()).toBe('委托')
    expect(wrapper.find('[data-test="td-tab-trades"]').text()).toBe('成交')
    expect(wrapper.find('[data-test="td-tab-positions"]').text()).toBe('持仓')
    expect(wrapper.find('[data-test="td-tab-funds"]').text()).toBe('资金')
    expect(wrapper.find('[data-test="td-tab-settlements"]').text()).toBe('结算单')
    expect(wrapper.find('[data-test="td-tab-transfers"]').text()).toBe('转账流水')
    // #738/#739/#935：新增 tab 追加在既有序列之后，顺序仍由 TAB_DEFS 唯一出口决定
    expect(wrapper.findAll('.ds-tab').map(node => node.text()))
      .toEqual(['委托', '成交', '持仓', '资金', '结算单', '转账流水'])
    expect(wrapper.find('[data-test="td-tab-orders"]').classes()).toContain('is-active')
    // #1378：页签迁到共享 Tabs（按钮组 role=group + aria-pressed）
    const tabsRoot = wrapper.find('.trading-data-view__tabs')
    expect(tabsRoot.attributes('role')).toBe('group')
    expect(tabsRoot.attributes('aria-label')).toBe('交易数据分区')
    expect(wrapper.find('[data-test="td-tab-orders"]').attributes('aria-pressed')).toBe('true')
    expect(wrapper.find('[data-test="td-tab-trades"]').attributes('aria-pressed')).toBe('false')
    expect(panelVisible(wrapper, '.orders-tab-stub')).toBe(true)
    expect(panelVisible(wrapper, '.trades-tab-stub')).toBe(false)
    expect(panelVisible(wrapper, '.positions-tab-stub')).toBe(false)
    expect(panelVisible(wrapper, '.funds-tab-stub')).toBe(false)
    expect(panelVisible(wrapper, '.settlements-tab-stub')).toBe(false)
    expect(panelVisible(wrapper, '.transfers-tab-stub')).toBe(false)
    wrapper.unmount()
  })

  it('默认选中最近一个有数据的交易日（选择器显示 YYYY-MM-DD）', async () => {
    const wrapper = mount(TradingDataView, { global: { stubs } })
    await flushPromises()

    expect(wrapper.find('.ds-dropdown__trigger-label').text()).toBe('2026-10-09')
    expect(wrapper.find('.orders-tab-stub').attributes('data-date')).toBe('20261009')
    expect(wrapper.find('.positions-tab-stub').attributes('data-date')).toBe('20261009')
    expect(wrapper.find('.funds-tab-stub').attributes('data-date')).toBe('20261009')
    // #739：结算单 tab 也收到同一交易日作用域（tab 内自带单账户下拉）
    expect(wrapper.find('.settlements-tab-stub').attributes('data-date')).toBe('20261009')
    // #935：转账流水 tab 也收到同一交易日作用域
    expect(wrapper.find('.transfers-tab-stub').attributes('data-date')).toBe('20261009')
    // #738：today = 当前交易日（历史端点 trading_day），资金 tab 的「刷新资金」按钮门控用
    expect(wrapper.find('.funds-tab-stub').attributes('data-today')).toBe('20261009')
    expect(wrapper.find('.positions-tab-stub').attributes('data-today')).toBe('20261009')
    wrapper.unmount()
  })

  it('统计条仅在「选中日期 = 当前交易日」时渲染，且位于 tab 栏上方', async () => {
    const wrapper = mount(TradingDataView, { global: { stubs } })
    await flushPromises()

    // 默认选中 days[0] = 当前交易日 → 统计条渲染
    expect(wrapper.find('[data-test="td-stats-bar"]').exists()).toBe(true)
    expect(childIndex(wrapper, '[data-test="td-stats-bar"]'))
      .toBeLessThan(childIndex(wrapper, '.ds-tabs'))
    // 统计条是页级口径：切 tab 不重建（它在 tab 栏之外）
    expect(wrapper.findAll('[data-test="td-stats-values"]')).toHaveLength(1)

    // 切到历史日 → 统计端点没有 date 参数（口径固定「当前交易日」），不得显示今日统计
    await selectDay(wrapper, 1)
    expect(wrapper.find('[data-test="td-stats-bar"]').exists()).toBe(false)
    // 但列表照常渲染（历史日仍可查询）
    expect(wrapper.find('[data-test="td-tab-orders"]').exists()).toBe(true)

    // 切回当前交易日 → 统计条恢复
    await selectDay(wrapper, 0)
    expect(wrapper.find('[data-test="td-stats-bar"]').exists()).toBe(true)
    wrapper.unmount()
  })

  it('切换交易日：六个 tab 收到新 date（历史直查作用域下发），资金 tab 的 today 不变', async () => {
    const wrapper = mount(TradingDataView, { global: { stubs } })
    await flushPromises()

    await selectDay(wrapper, 1)

    expect(wrapper.find('.orders-tab-stub').attributes('data-date')).toBe('20261008')
    expect(wrapper.find('.trades-tab-stub').attributes('data-date')).toBe('20261008')
    expect(wrapper.find('.positions-tab-stub').attributes('data-date')).toBe('20261008')
    expect(wrapper.find('.funds-tab-stub').attributes('data-date')).toBe('20261008')
    expect(wrapper.find('.settlements-tab-stub').attributes('data-date')).toBe('20261008')
    expect(wrapper.find('.transfers-tab-stub').attributes('data-date')).toBe('20261008')
    // today 是「当前交易日」事实，不随所选历史日变化（否则历史日期也能点刷新资金）
    expect(wrapper.find('.funds-tab-stub').attributes('data-today')).toBe('20261009')
    wrapper.unmount()
  })

  it('交易库可读但无历史交易日 → 页面空态，不挂 tab（没有可查询的作用域）', async () => {
    vi.mocked(tdApi.getHistoryDays).mockResolvedValue({
      available: true,
      trading_day: '20261009',
      days: [],
    })
    const wrapper = mount(TradingDataView, { global: { stubs } })
    await flushPromises()

    expect(wrapper.find('[data-test="td-history-empty"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="td-tab-orders"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-tab-trades"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-tab-positions"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-tab-funds"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-tab-settlements"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-tab-transfers"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('历史端点降级（available:false）→ 页面级降级提示 + 重试；重试成功后挂 tab', async () => {
    vi.mocked(tdApi.getHistoryDays).mockResolvedValue({
      available: false,
      reason: 'not_found',
    })
    const wrapper = mount(TradingDataView, { global: { stubs } })
    await flushPromises()

    const degraded = wrapper.find('[data-test="td-history-degraded"]')
    expect(degraded.exists()).toBe(true)
    expect(degraded.text()).toContain('交易库尚未建立')
    expect(wrapper.find('[data-test="td-tab-orders"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-tab-positions"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-tab-funds"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-tab-settlements"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-tab-transfers"]').exists()).toBe(false)

    // 重试：库恢复后可进入正常页
    vi.mocked(tdApi.getHistoryDays).mockResolvedValue({
      available: true,
      trading_day: '20261009',
      days: ['20261009'],
    })
    await wrapper.find('[data-test="td-history-retry"]').trigger('click')
    await flushPromises()

    expect(tdApi.getHistoryDays).toHaveBeenCalledTimes(2)
    expect(wrapper.find('[data-test="td-history-degraded"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-tab-orders"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="td-tab-positions"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="td-tab-funds"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="td-tab-settlements"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="td-tab-transfers"]').exists()).toBe(true)
    wrapper.unmount()
  })

  it('账户注册表未装配（no_gateway_snapshot）→ 整体降级，不伪造已删除标记', async () => {
    vi.mocked(tdApi.getHistoryAccounts).mockResolvedValue({
      available: false,
      reason: 'no_gateway_snapshot',
    })
    const wrapper = mount(TradingDataView, { global: { stubs } })
    await flushPromises()

    const degraded = wrapper.find('[data-test="td-history-degraded"]')
    expect(degraded.exists()).toBe(true)
    expect(degraded.text()).toContain('账户注册表尚未就绪')
    expect(wrapper.find('[data-test="td-tab-orders"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-tab-positions"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-tab-funds"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-tab-settlements"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-tab-transfers"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('HTTP 失败 → 页面错误态 + 重试（与降级区分：请求没拿到结论）', async () => {
    vi.mocked(tdApi.getHistoryDays).mockRejectedValue(new Error('network down'))
    const wrapper = mount(TradingDataView, { global: { stubs } })
    await flushPromises()

    const error = wrapper.find('[data-test="td-history-error"]')
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('network down')
    expect(wrapper.find('[data-test="td-history-degraded"]').exists()).toBe(false)

    vi.mocked(tdApi.getHistoryDays).mockResolvedValue({
      available: true,
      trading_day: '20261009',
      days: ['20261009'],
    })
    await wrapper.find('[data-test="td-history-retry"]').trigger('click')
    await flushPromises()
    expect(wrapper.find('[data-test="td-history-error"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-tab-orders"]').exists()).toBe(true)
    wrapper.unmount()
  })

  it('点击「成交」「持仓」「资金」「结算单」「转账流水」切换面板（已挂载面板保留在 DOM 但隐藏，v-show 不销毁）', async () => {
    const wrapper = mount(TradingDataView, { global: { stubs } })
    await flushPromises()

    await wrapper.find('[data-test="td-tab-trades"]').trigger('click')
    expect(wrapper.find('[data-test="td-tab-trades"]').classes()).toContain('is-active')
    expect(panelVisible(wrapper, '.trades-tab-stub')).toBe(true)
    expect(wrapper.find('.orders-tab-stub').exists()).toBe(true)
    expect(panelVisible(wrapper, '.orders-tab-stub')).toBe(false)

    // #738：持仓 / 资金 tab 与既有两 tab 共用同一套 TAB_DEFS + v-show 面板结构
    await wrapper.find('[data-test="td-tab-positions"]').trigger('click')
    expect(panelVisible(wrapper, '.positions-tab-stub')).toBe(true)
    expect(panelVisible(wrapper, '.funds-tab-stub')).toBe(false)
    expect(panelVisible(wrapper, '.trades-tab-stub')).toBe(false)

    await wrapper.find('[data-test="td-tab-funds"]').trigger('click')
    expect(panelVisible(wrapper, '.funds-tab-stub')).toBe(true)
    expect(panelVisible(wrapper, '.positions-tab-stub')).toBe(false)

    // #739：结算单 tab 是 TAB_DEFS 的第 5 项，切换语义与其它 tab 完全一致
    await wrapper.find('[data-test="td-tab-settlements"]').trigger('click')
    expect(wrapper.find('[data-test="td-tab-settlements"]').classes()).toContain('is-active')
    expect(panelVisible(wrapper, '.settlements-tab-stub')).toBe(true)
    expect(panelVisible(wrapper, '.funds-tab-stub')).toBe(false)

    // #935：转账流水 tab 是 TAB_DEFS 的第 6 项，切换语义与其它 tab 完全一致
    await wrapper.find('[data-test="td-tab-transfers"]').trigger('click')
    expect(wrapper.find('[data-test="td-tab-transfers"]').classes()).toContain('is-active')
    expect(panelVisible(wrapper, '.transfers-tab-stub')).toBe(true)
    expect(panelVisible(wrapper, '.settlements-tab-stub')).toBe(false)
    expect(panelVisible(wrapper, '.funds-tab-stub')).toBe(false)

    await wrapper.find('[data-test="td-tab-orders"]').trigger('click')
    expect(panelVisible(wrapper, '.orders-tab-stub')).toBe(true)
    expect(panelVisible(wrapper, '.funds-tab-stub')).toBe(false)
    expect(panelVisible(wrapper, '.settlements-tab-stub')).toBe(false)
    expect(panelVisible(wrapper, '.transfers-tab-stub')).toBe(false)
    wrapper.unmount()
  })

  it('成交面板挂的是真实成交列表组件（历史直查，不再有占位文案）', async () => {
    // 不 stub TradesTab：断言真实组件挂载（真实列表在无数据时给出「该交易日暂无成交」空态）。
    // 其余 tab 仍 stub（它们各自的真实渲染由自己的 spec 覆盖）。
    const wrapper = mount(TradingDataView, {
      global: {
        stubs: {
          OrdersTab: stubs.OrdersTab,
          PositionsTab: stubs.PositionsTab,
          FundsTab: stubs.FundsTab,
          SettlementTab: stubs.SettlementTab,
        },
      },
    })
    await flushPromises()

    await wrapper.find('[data-test="td-tab-trades"]').trigger('click')
    await flushPromises()

    expect(wrapper.find('[data-test="td-trades-placeholder"]').exists()).toBe(false)
    expect(wrapper.text()).not.toContain('成交列表将在后续版本提供')
    expect(wrapper.find('[data-test="td-trades-empty"]').exists()).toBe(true)
    // 真实成交列表按历史作用域（date + 历史账户集）直查成交端点，不误用委托端点
    expect(tdApi.getTrades).toHaveBeenCalledWith({ limit: 200, date: '20261009', accounts: undefined })
    expect(tdApi.getOrders).not.toHaveBeenCalled()
    wrapper.unmount()
  })

  it('转账流水面板挂的是真实转账流水列表组件，按当前选中交易日与账户作用域调用 getTransfers（切 tab 后作用域正确）', async () => {
    // 不 stub TransfersTab：断言真实组件挂载（v-show 面板挂载即按当前作用域拉首屏）。
    // 其余 tab 仍 stub（它们各自的真实渲染由自己的 spec 覆盖）。
    const wrapper = mount(TradingDataView, {
      global: {
        stubs: {
          OrdersTab: stubs.OrdersTab,
          TradesTab: stubs.TradesTab,
          PositionsTab: stubs.PositionsTab,
          FundsTab: stubs.FundsTab,
          SettlementTab: stubs.SettlementTab,
        },
      },
    })
    await flushPromises()

    expect(tdApi.getTransfers).toHaveBeenCalledWith({
      limit: 200,
      date: '20261009',
      accounts: undefined,
    })
    expect(tdApi.getOrders).not.toHaveBeenCalled()

    // 切到历史交易日后：真实 tab 按新交易日作用域重拉首页
    await selectDay(wrapper, 1)
    expect(tdApi.getTransfers).toHaveBeenLastCalledWith({
      limit: 200,
      date: '20261008',
      accounts: undefined,
    })

    // 切到转账流水 tab：面板显示、空态正确（不重复显示交易日列）
    await wrapper.find('[data-test="td-tab-transfers"]').trigger('click')
    await flushPromises()
    expect(wrapper.find('[data-test="td-tab-transfers"]').classes()).toContain('is-active')
    expect(wrapper.find('[data-test="td-transfers-empty"]').exists()).toBe(true)
    expect(wrapper.findAll('[data-test="td-transfers-header"] .td-transfer__col--head')
      .map(cell => cell.text())).not.toContain('交易日')
    expect(tdApi.getTransfers).toHaveBeenLastCalledWith({
      limit: 200,
      date: '20261008',
      accounts: undefined,
    })
    wrapper.unmount()
  })
})

// ===== #1235：断线重连后的数据面恢复（ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条）=====
describe('TradingDataView（#1235 重连数据面恢复）', () => {
  function deferred<T>(): { promise: Promise<T>; resolve: (value: T) => void } {
    let resolve!: (value: T) => void
    const promise = new Promise<T>(r => { resolve = r })
    return { promise, resolve }
  }

  beforeEach(() => {
    setActivePinia(createPinia())
    __resetTdStatsSchedulerForTests()
    __resetTdBatchSchedulerForTests()
    vi.useFakeTimers()
    vi.resetAllMocks()
    mockHistoryReady()
    installViewport(1024)
    vi.mocked(tdApi.getStats).mockResolvedValue({
      available: true as const,
      trading_day: '20261009',
      online_accounts: ['acc_a'],
      stats: { total_orders: 1240, total_volume: 2480, unfilled_orders: 12, unfilled_volume: 21 },
    })
    vi.mocked(tdApi.getTrades).mockResolvedValue({
      available: true as const,
      trading_day: '20261009',
      online_accounts: ['acc_a'],
      items: [],
      next_cursor: null,
    })
    vi.mocked(tdApi.getTransfers).mockResolvedValue({
      available: true as const,
      trading_day: '20261009',
      online_accounts: ['acc_a'],
      items: [],
      next_cursor: null,
    })
    vi.mocked(tdApi.listAccounts).mockResolvedValue({ available: true, accounts: [] })
  })
  afterEach(() => {
    vi.useRealTimers()
    __resetTdStatsSchedulerForTests()
    __resetTdBatchSchedulerForTests()
    vi.unstubAllGlobals()
  })

  it('mount ready 后 runDataRecovery 重拉历史端点、tab 不卸载、数据更新且保留已选交易日', async () => {
    const wrapper = mount(TradingDataView, { global: { stubs } })
    await flushPromises()
    expect(tdApi.getHistoryDays).toHaveBeenCalledTimes(1)
    expect(tdApi.getHistoryAccounts).toHaveBeenCalledTimes(1)

    // 用户切到历史交易日 10-08：重连后应保留该选择
    await selectDay(wrapper, 1)
    expect(wrapper.find('.orders-tab-stub').attributes('data-date')).toBe('20261008')
    const ordersEl = wrapper.find('.orders-tab-stub').element

    // 重连：历史端点的回包先挂住，验证期间 tab 保持挂载（不得走会置 loadingHistory 的路径）
    const days = deferred<Awaited<ReturnType<typeof tdApi.getHistoryDays>>>()
    const accounts = deferred<Awaited<ReturnType<typeof tdApi.getHistoryAccounts>>>()
    vi.mocked(tdApi.getHistoryDays).mockImplementation(() => days.promise)
    vi.mocked(tdApi.getHistoryAccounts).mockImplementation(() => accounts.promise)
    const recovery = runDataRecovery()
    await nextTick()
    expect(wrapper.find('[data-test="td-history-loading"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-tab-orders"]').exists()).toBe(true)
    expect(wrapper.find('.orders-tab-stub').element).toBe(ordersEl)

    days.resolve({ available: true, trading_day: '20261010', days: ['20261010', '20261008'] })
    accounts.resolve({
      available: true,
      accounts: [{ account_id: 'acc_new', account_name: '新账户', deleted: false }],
    })
    await recovery
    await flushPromises()

    expect(tdApi.getHistoryDays).toHaveBeenCalledTimes(2)
    expect(tdApi.getHistoryAccounts).toHaveBeenCalledTimes(2)
    expect(wrapper.find('.orders-tab-stub').element).toBe(ordersEl)
    expect(wrapper.find('.funds-tab-stub').attributes('data-today')).toBe('20261010')
    // 旧选择仍在新的 days 中 → 保留（不跳到 days[0] 2026-10-10）
    expect(wrapper.find('.ds-dropdown__trigger-label').text()).toBe('2026-10-08')
    expect(wrapper.find('.orders-tab-stub').attributes('data-date')).toBe('20261008')
    wrapper.unmount()
  })

  it('初始错误态后重连成功恢复：在途保留错误态，成功后清除并出现交易日选择器与 tab', async () => {
    vi.mocked(tdApi.getHistoryDays).mockRejectedValue(new Error('network down'))
    const wrapper = mount(TradingDataView, { global: { stubs } })
    await flushPromises()
    expect(wrapper.find('[data-test="td-history-error"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="td-tab-orders"]').exists()).toBe(false)

    const days = deferred<Awaited<ReturnType<typeof tdApi.getHistoryDays>>>()
    const accounts = deferred<Awaited<ReturnType<typeof tdApi.getHistoryAccounts>>>()
    vi.mocked(tdApi.getHistoryDays).mockImplementation(() => days.promise)
    vi.mocked(tdApi.getHistoryAccounts).mockImplementation(() => accounts.promise)
    const recovery = runDataRecovery()
    await nextTick()
    // 静默刷新在途期间保留旧错误提示，不闪空态、不置整页 loading
    expect(wrapper.find('[data-test="td-history-error"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="td-history-loading"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-tab-orders"]').exists()).toBe(false)

    days.resolve({ available: true, trading_day: '20261009', days: ['20261009'] })
    accounts.resolve({
      available: true,
      accounts: [{ account_id: 'acc_a', account_name: '主账户', deleted: false }],
    })
    await recovery
    await flushPromises()

    expect(wrapper.find('[data-test="td-history-error"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-history-degraded"]').exists()).toBe(false)
    expect(wrapper.find('.ds-dropdown__trigger-label').text()).toBe('2026-10-09')
    expect(wrapper.find('[data-test="td-tab-orders"]').exists()).toBe(true)
    expect(wrapper.find('.orders-tab-stub').exists()).toBe(true)
    wrapper.unmount()
  })

  it('已就绪后重连刷新失败/降级仍保留 tab 与旧数据（不回落整页错误/降级态）', async () => {
    const wrapper = mount(TradingDataView, { global: { stubs } })
    await flushPromises()
    const ordersEl = wrapper.find('.orders-tab-stub').element

    vi.mocked(tdApi.getHistoryDays).mockRejectedValue(new Error('network down'))
    await runDataRecovery()
    await flushPromises()
    expect(wrapper.find('[data-test="td-history-error"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-history-degraded"]').exists()).toBe(false)
    expect(wrapper.find('.orders-tab-stub').exists()).toBe(true)
    expect(wrapper.find('.orders-tab-stub').element).toBe(ordersEl)
    expect(wrapper.find('.funds-tab-stub').attributes('data-today')).toBe('20261009')
    expect(wrapper.find('.ds-dropdown__trigger-label').text()).toBe('2026-10-09')

    // 降级响应（available:false）同样保留既有数据与 tab
    vi.mocked(tdApi.getHistoryDays).mockResolvedValue({ available: false, reason: 'not_found' })
    await runDataRecovery()
    await flushPromises()
    expect(wrapper.find('[data-test="td-history-degraded"]').exists()).toBe(false)
    expect(wrapper.find('.orders-tab-stub').exists()).toBe(true)
    expect(wrapper.find('.funds-tab-stub').attributes('data-today')).toBe('20261009')
    wrapper.unmount()
  })

  it('卸载后 runDataRecovery 不再请求历史端点', async () => {
    const wrapper = mount(TradingDataView, { global: { stubs } })
    await flushPromises()
    expect(tdApi.getHistoryDays).toHaveBeenCalledTimes(1)
    expect(tdApi.getHistoryAccounts).toHaveBeenCalledTimes(1)
    wrapper.unmount()
    vi.mocked(tdApi.getHistoryDays).mockClear()
    vi.mocked(tdApi.getHistoryAccounts).mockClear()

    await runDataRecovery()

    expect(tdApi.getHistoryDays).not.toHaveBeenCalled()
    expect(tdApi.getHistoryAccounts).not.toHaveBeenCalled()
  })
})
