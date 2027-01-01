import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { nextTick } from 'vue'
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import { DOMWrapper, mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import TradesTab from '../TradesTab.vue'
import {
  TD_BATCH_INTERVAL_MS,
  __resetTdBatchSchedulerForTests,
  useTdTradesStore,
} from '@/stores/tdTrades'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { useAuthStore } from '@/stores/auth'
import { useToastStore } from '@/stores/toast'
import { installClipboardStub, restoreClipboard } from '@/test-utils/clipboard'
import { installDownloadStub, readCsvBlob } from './exportTestHelpers'
import type { DownloadStub } from './exportTestHelpers'
import { createStyleRuleBody } from './styleRuleBody'
import { installViewport } from '@/test-utils/viewportStub'
import { COLUMN_WIDTHS_STORAGE_KEY } from '@/composables/dataBrowserColumnWidths'
import {
  TABLE_COLUMN_STATE_STORAGE_KEY,
  TABLE_COLUMN_STATE_VERSION,
} from '@/composables/useTableColumnState'
import { tdApi } from '@/api/td'
import { userPreferencesApi } from '@/api/preferences'
import type { TdHistoryAccountEntry } from '@/api/td'
import type { TdTradeRow } from '@/types/api'

vi.mock('@/api/td', () => ({
  tdApi: { getOrders: vi.fn(), getTrades: vi.fn() },
}))

// #1370：行排序只存本机（不写远端偏好）；登录用户下列状态同步适配器会订阅偏好端点，
// 这里顶掉它，避免用例触发真实 fetch（行排序用例不关心列状态远端同步）。
vi.mock('@/api/preferences', () => ({
  userPreferencesApi: { get: vi.fn(), put: vi.fn() },
}))

// 虚拟滚动容器：真实 RecycleScroller 依赖 DOM 尺寸/虚拟化计算，测试以「全量渲染 + 暴露
// scrollToItem」的 stub 替代（口径同 OrdersTab.spec.ts）。keyField 允许函数（成交用
// 业务键函数而非行内数值列，见设计 §4.3）。
const scrollToItem = vi.fn()
vi.mock('vue-virtual-scroller', () => ({
  RecycleScroller: {
    name: 'RecycleScroller',
    props: {
      items: { type: Array, default: () => [] },
      itemSize: { type: Number, default: 36 },
      keyField: { type: [String, Function], default: 'order_id' },
      emitUpdate: { type: Boolean, default: false },
    },
    emits: ['update'],
    setup(_props: unknown, { expose }: { expose: (api: Record<string, unknown>) => void }) {
      expose({ scrollToItem, scrollToPosition: vi.fn() })
    },
    template: `
      <div class="stub-scroller">
        <button
          type="button"
          data-test="stub-scroll-end"
          @click="$emit('update', 0, items.length - 1, items.length - 1, items.length - 1)"
        />
        <button
          type="button"
          data-test="stub-scroll-top"
          @click="$emit('update', 0, 9, 0, 9)"
        />
        <div v-for="(item, index) in items" :key="index" class="stub-row" :data-trade-id="item.trade_id">
          <slot :item="item" :index="index" />
        </div>
      </div>`,
  },
}))

/** TradesTab.vue 源码：scoped style 在 jsdom 里不注入，横向滚动 / grid 宽度只能做规则文本断言（同 DataView.spec.ts） */
const tradesTabSource = readFileSync(
  join(dirname(fileURLToPath(import.meta.url)), '..', 'TradesTab.vue'),
  'utf8',
)

/** 取 TradesTab.vue scoped style 里某选择器的规则体（选择器按整行字面量匹配，同 DataView.spec.ts） */
const styleRuleBody = createStyleRuleBody(tradesTabSource, 'TradesTab.vue')

const SELECTED_DAY = '20261009'

function meta(overrides: Partial<TdHistoryAccountEntry> = {}): TdHistoryAccountEntry {
  return { account_id: 'acc_a', account_name: '', deleted: false, ...overrides }
}

/** 页面下发的最小 props（与 TradingDataView 实际传入同形，#737） */
function props(overrides: Record<string, unknown> = {}) {
  return {
    date: SELECTED_DAY,
    accountOptions: ['acc_a', 'acc_b'],
    accountMeta: [meta(), meta({ account_id: 'acc_b' })],
    ...overrides,
  }
}

function trade(overrides: Partial<TdTradeRow> = {}): TdTradeRow {
  const tradeId = overrides.trade_id ?? 't1'
  return {
    account_id: 'acc_a',
    date: '20261009',
    trade_id: tradeId,
    order_id: 10231,
    strategy_id: 'stg_demo',
    instrument_id: 'rb2601',
    exchange_id: 'SHFE',
    direction: 'Long',
    position_effect: 'Open',
    price: 3512.3,
    volume: 1,
    time: 32405,
    price_decimals: 1,
    seq: 1,
    sort_key: `k-${tradeId}`,
    ...overrides,
  }
}

function listResponse(items: TdTradeRow[], overrides: Record<string, unknown> = {}) {
  return {
    available: true as const,
    trading_day: '20261009',
    online_accounts: ['acc_a'],
    items,
    next_cursor: null,
    ...overrides,
  }
}

const LIST_PROPS = props()

/** 表头当前的生效顺序（用列宽手柄的 data-test 读出列 key，与面板行顺序可比） */
function headerColumnKeys(wrapper: ReturnType<typeof mount>): string[] {
  return wrapper.findAll('.td-trades__header [data-test^="td-trades-resize-"]')
    .map(handle => (handle.attributes('data-test') ?? '').replace('td-trades-resize-', ''))
}

/** 面板行当前的顺序（含隐藏列） */
function dialogColumnKeys(): string[] {
  return bodyDom().findAll('[data-test^="td-column-row-"]')
    .map(rowEl => (rowEl.attributes('data-test') ?? '').replace('td-column-row-', ''))
}

/** 挂载并等首屏两行数据就绪（列宽 / 列定制两个 describe 共用） */
async function mountLoaded(): Promise<ReturnType<typeof mount>> {
  vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([
    trade({ trade_id: 't1' }),
    trade({ trade_id: 't2' }),
  ]))
  const wrapper = mount(TradesTab, { props: LIST_PROPS })
  await flushPromises()
  return wrapper
}

/** Modal 已 Teleport 到 body（#1119）：对话框内元素不在 wrapper 内，统一从 document.body 查 */
const bodyDom = () => new DOMWrapper(document.body)

// 用例结束确认 Teleport 到 body 的弹窗无残留并兜底清理，避免跨用例 DOM 泄漏（#1119）
afterEach(() => {
  const leaked = document.body.querySelector('[role="dialog"]')
  document.body.querySelectorAll('.modal-overlay').forEach((el) => el.remove())
  expect(leaked, '用例结束时 body 留有残留对话框').toBeNull()
})

describe('TradesTab 历史直查渲染与交互（#737，契约 rest §2.9）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    __resetTdBatchSchedulerForTests()
    vi.useFakeTimers()
    vi.resetAllMocks()
    scrollToItem.mockClear()
    localStorage.clear()
    installViewport(1024)
  })
  afterEach(() => {
    vi.useRealTimers()
    __resetTdBatchSchedulerForTests()
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  it('挂载时按历史作用域（date + 历史账户集）拉成交基线并渲染列', async () => {
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([trade()]))
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()

    // 历史直查：请求带 date（作用域），不带 accounts = 该交易日全部账户
    expect(tdApi.getTrades).toHaveBeenCalledWith({
      limit: 200,
      date: SELECTED_DAY,
      accounts: undefined,
    })
    // 成交 tab 绝不拉委托端点
    expect(tdApi.getOrders).not.toHaveBeenCalled()
    expect(wrapper.findAll('.stub-row')).toHaveLength(1)

    const header = wrapper.find('[data-test="td-trades-header"]').text()
    // #793：新增日期 / 交易所 / 成交编号列，「成交价 / 成交量」改名「价格 / 数量」
    // #848：账户拆成「账户名称」+「账户 ID」（不再是单个「账户」标签）
    const headerLabels = ['日期', '时间', '账户名称', '账户 ID', '合约', '交易所', '方向', '开平', '价格', '数量', '成交编号', '委托号', '策略ID']
    for (const label of headerLabels) {
      expect(header).toContain(label)
    }
    // 表头逐字 + 列数：每列一个表头单元格，标签集合与顺序 = headerLabels
    expect(wrapper.findAll('[data-test="td-trades-header"] .td-trade__col--head')
      .map(cell => cell.text())).toEqual(headerLabels)

    const text = wrapper.text()
    // #793：顶部「交易日 xxx · 显示 N 条」文字行已移除（交易日由页面壳的日期选择器承担）
    expect(wrapper.find('.td-trades__meta').exists()).toBe(false)
    expect(text).not.toContain('交易日 2026-10-09')
    // #793 新列：日期（YYYYMMDD → YYYY-MM-DD）/ 交易所 / 成交编号
    expect(wrapper.find('.stub-row .td-trade__col--date').text()).toBe('2026-10-09')
    expect(wrapper.find('.stub-row .td-trade__col--exchange').text()).toBe('SHFE')
    expect(wrapper.find('.stub-row .td-trade__col--trade-id').text()).toBe('t1')
    expect(text).toContain('09:00:05')  // 32405s
    // #848：账户名称列（本用例未配置展示名 → 回落 account_id）+ 账户 ID 列
    expect(wrapper.find('.stub-row .td-trade__col--account').text()).toBe('acc_a')
    expect(wrapper.find('.stub-row .td-trade__col--account-id').text()).toBe('acc_a')
    expect(text).toContain('rb2601')
    expect(text).toContain('买')
    expect(text).toContain('开仓')
    expect(text).toContain('3512.3')    // price_decimals=1
    expect(text).toContain('10231')     // order_id
    expect(text).toContain('stg_demo')
    // #792：方向色语义与仪表盘一致——Long（买）= trade-buy（涨色红），不染卖色
    const longCell = wrapper.get('.stub-row .td-trade__col--direction')
    expect(longCell.classes()).toContain('trade-buy')
    expect(longCell.classes()).not.toContain('trade-sell')
    wrapper.unmount()
  })

  it('方向色语义与仪表盘一致（#792）：买 = trade-buy、卖 = trade-sell、净/未知不染色', async () => {
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([
      trade({ trade_id: 't-long', direction: 'Long' }),
      trade({ trade_id: 't-short', direction: 'Short' }),
      trade({ trade_id: 't-net', direction: 'Net' }),
      trade({ trade_id: 't-unknown', direction: 'Unknown' }),
    ]))
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()

    /** 按方向文案取方向单元格（行序由 sort_key 决定，不依赖渲染顺序） */
    const cell = (text: string) =>
      wrapper.findAll('.stub-row .td-trade__col--direction').find(node => node.text() === text)!

    const buy = cell('买')
    expect(buy.classes()).toContain('trade-buy')
    expect(buy.classes()).not.toContain('trade-sell')
    // 方向语义类仍在（列宽自 #793 起由行内 width 给出，不再由 CSS flex 类承担）
    expect(buy.classes()).toContain('td-trade__col--direction')

    const sell = cell('卖')
    expect(sell.classes()).toContain('trade-sell')
    expect(sell.classes()).not.toContain('trade-buy')

    for (const text of ['净', '未知']) {
      const neutral = cell(text)
      expect(neutral.classes()).not.toContain('trade-buy')
      expect(neutral.classes()).not.toContain('trade-sell')
    }
    wrapper.unmount()
  })

  it('账户名称列显示 account_name、账户 ID 列显示 id 文本；过滤参数仍是 id（ADR 0056/#470 AC3）', async () => {
    useTdAccountsStore().applyTdConfig('dztd_ctp', {
      qry_min_interval_ms: 1100,
      accounts: [{ account_id: 'acc_a', account_name: '主账户', enabled: true, ext: { broker_id: '9999', password: '****' } }],
      ext: {},
    })
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([trade()]))
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()

    const nameCell = wrapper.find('.stub-row .td-trade__col--account')
    expect(nameCell.text()).toBe('主账户')
    // #848：账户 ID 从悬停 title 提升为独立列（可复制）；#1233 起任何宽度都默认渲染
    const idCell = wrapper.find('.stub-row .td-trade__col--account-id')
    expect(idCell.text()).toBe('acc_a')

    await wrapper.find('[aria-controls="td-trade-account-filter"]').trigger('click')
    const labels = wrapper.findAll('.td-trades__filter-label').map(node => node.text())
    expect(labels).toContain('主账户')
    expect(labels).toContain('acc_b')
    const boxes = wrapper.findAll('[data-test="td-trade-account-filter"] input[type="checkbox"]')
    expect(boxes[0].attributes('aria-label')).toBe('筛选账户 主账户')
    expect(boxes[0].attributes('title')).toBe('acc_a')
    wrapper.unmount()
  })

  it('账户名称单元格复用共享详情入口（#889：其余三表与委托表同一实现）', async () => {
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([trade()]))
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()

    const nameCell = wrapper.get('.stub-row .td-trade__col--account')
    expect(nameCell.element.tagName).toBe('BUTTON')
    expect(nameCell.attributes('aria-label')).toBe('查看账户 acc_a 的账户 ID')
    await nameCell.trigger('click')
    expect(bodyDom().get('[data-test="td-account-detail-name"]').text()).toBe('acc_a')
    expect(bodyDom().get('[data-test="td-account-detail-id"]').text()).toBe('acc_a')
    wrapper.unmount()
  })

  it('已删除账户：标灰 + 「已删除」徽标，且仍可筛选（历史数据必须可回看）', async () => {
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([trade()]))
    const wrapper = mount(TradesTab, {
      props: props({
        accountOptions: ['acc_a', 'acc_gone'],
        accountMeta: [
          meta({ account_id: 'acc_a' }),
          meta({ account_id: 'acc_gone', account_name: '', deleted: true }),
        ],
      }),
    })
    await flushPromises()

    await wrapper.find('[aria-controls="td-trade-account-filter"]').trigger('click')
    const labels = wrapper.findAll('.td-trades__filter-label')
    expect(labels).toHaveLength(2)

    const goneLabel = labels[1]
    expect(goneLabel.text()).toContain('acc_gone')
    expect(goneLabel.text()).toContain('已删除')
    expect(goneLabel.classes()).toContain('td-trades__filter-label--deleted')
    expect(goneLabel.find('[data-test="td-account-deleted-badge"]').exists()).toBe(true)
    expect(labels[0].find('[data-test="td-account-deleted-badge"]').exists()).toBe(false)

    // 仍可勾选：取消 acc_a 后按已删除账户过滤重拉
    const boxes = wrapper.findAll('[data-test="td-trade-account-filter"] input[type="checkbox"]')
    expect((boxes[1].element as HTMLInputElement).disabled).toBe(false)
    vi.mocked(tdApi.getTrades).mockResolvedValueOnce(
      listResponse([trade({ trade_id: 't2', account_id: 'acc_gone' })]))
    await boxes[0].setValue(false)
    await flushPromises()

    expect(tdApi.getTrades).toHaveBeenLastCalledWith({
      limit: 200,
      date: SELECTED_DAY,
      accounts: ['acc_gone'],
    })
    expect(wrapper.find('.stub-row').exists()).toBe(true)
    wrapper.unmount()
  })

  it('成交价按行内 price_decimals 做 toFixed（不自行推断小数位）', async () => {
    // 同一成交价、三种行内精度：输出必须跟着 price_decimals 走（契约 rest §2.9.6）
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([
      trade({ trade_id: 't1', price: 3512.5, price_decimals: 1, sort_key: 'k3' }),
      trade({ trade_id: 't2', price: 3512.5, price_decimals: 3, sort_key: 'k2' }),
      trade({ trade_id: 't3', price: 3512.5, price_decimals: 0, sort_key: 'k1' }),
    ]))
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()

    const cells = wrapper.findAll('.stub-row .td-trade__col').map(cell => cell.text())
    expect(cells).toContain('3512.5')
    expect(cells).toContain('3512.500')
    expect(cells).toContain('3513')
    wrapper.unmount()
  })

  it('行 key 用成交业务键（account|date|exchange|trade_id），不是 trade_id 单键', async () => {
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([
      trade({ trade_id: '1', exchange_id: 'SHFE' }),
      trade({ trade_id: '1', exchange_id: 'CZCE', sort_key: 'k2' }),
    ]))
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()

    const keyField = wrapper.findComponent({ name: 'RecycleScroller' }).props('keyField') as
      (row: TdTradeRow) => string
    expect(keyField(trade({ trade_id: '9', exchange_id: 'DCE' }))).toBe('acc_a|20261009|DCE|9')
    expect(wrapper.findAll('.stub-row')).toHaveLength(2)
    wrapper.unmount()
  })

  it('首屏加载中显示加载态，不抢先显示空态', async () => {
    let resolveRequest: (value: unknown) => void = () => {}
    vi.mocked(tdApi.getTrades).mockReturnValue(new Promise((resolve) => {
      resolveRequest = resolve as (value: unknown) => void
    }) as never)
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await nextTick()

    expect(wrapper.text()).toContain('加载中')
    expect(wrapper.find('[data-test="td-trades-empty"]').exists()).toBe(false)

    resolveRequest(listResponse([]))
    await flushPromises()
    expect(wrapper.find('[data-test="td-trades-empty"]').exists()).toBe(true)
    wrapper.unmount()
  })

  it('无历史账户 → 「暂无历史账户」空态（不再有「无在线交易账户」历史页文案）', async () => {
    vi.mocked(tdApi.getTrades).mockResolvedValue(
      listResponse([], { trading_day: null, online_accounts: [] }))
    const wrapper = mount(TradesTab, { props: props({ accountOptions: [], accountMeta: [] }) })
    await flushPromises()

    const empty = wrapper.find('[data-test="td-trades-empty"]')
    expect(empty.text()).toContain('暂无历史账户')
    expect(empty.text()).not.toContain('无在线交易账户')
    wrapper.unmount()
  })

  it('有历史账户但该日无行 → 「该交易日暂无成交」空态', async () => {
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([]))
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()

    const empty = wrapper.find('[data-test="td-trades-empty"]')
    expect(empty.text()).toContain('该交易日暂无成交')
    expect(empty.text()).not.toContain('无在线交易账户')
    wrapper.unmount()
  })

  it('降级响应展示统一降级提示条（不白屏、不显示 0 冒充数据、不显示空态）', async () => {
    vi.mocked(tdApi.getTrades).mockResolvedValue({ available: false, reason: 'not_found' })
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()

    const banner = wrapper.find('[data-test="td-degraded-banner"]')
    expect(banner.exists()).toBe(true)
    expect(banner.text()).toContain('交易数据')
    expect(wrapper.findAll('.stub-row')).toHaveLength(0)
    expect(wrapper.find('[data-test="td-trades-empty"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('虚拟滚动开启 update 事件（否则预取永不触发）', async () => {
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([trade()]))
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()

    expect(wrapper.findComponent({ name: 'RecycleScroller' }).props('emitUpdate')).toBe(true)
    wrapper.unmount()
  })

  it('滚动接近底部时按游标预取下一页（作用域 date 不丢）', async () => {
    vi.mocked(tdApi.getTrades).mockResolvedValueOnce(
      listResponse([trade({ trade_id: 't1', sort_key: 'k2' })], { next_cursor: 'c1' }))
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()
    expect(tdApi.getTrades).toHaveBeenCalledTimes(1)

    vi.mocked(tdApi.getTrades).mockResolvedValueOnce(
      listResponse([trade({ trade_id: 't0', sort_key: 'k1', seq: 0 })]))
    await wrapper.find('[data-test="stub-scroll-end"]').trigger('click')
    await flushPromises()

    expect(tdApi.getTrades).toHaveBeenLastCalledWith({
      limit: 200,
      cursor: 'c1',
      date: SELECTED_DAY,
      accounts: undefined,
    })
    expect(wrapper.findAll('.stub-row')).toHaveLength(2)
    wrapper.unmount()
  })

  it('账户筛选：默认全选（选项来自历史账户集），取消一个账户后按 accounts + date 重拉', async () => {
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([trade()]))
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()

    await wrapper.find('[aria-controls="td-trade-account-filter"]').trigger('click')
    const boxes = wrapper.findAll('[data-test="td-trade-account-filter"] input[type="checkbox"]')
    expect(boxes).toHaveLength(2)
    expect(boxes.every(box => (box.element as HTMLInputElement).checked)).toBe(true)

    vi.mocked(tdApi.getTrades).mockResolvedValueOnce(listResponse([trade({ trade_id: 't2' })]))
    await boxes[1].trigger('change')
    await flushPromises()

    expect(tdApi.getTrades).toHaveBeenLastCalledWith({
      limit: 200,
      date: SELECTED_DAY,
      accounts: ['acc_a'],
    })
    expect(wrapper.text()).toContain('账户 1/2')
    wrapper.unmount()
  })

  it('不允许取消最后一个账户（空筛选在契约里等价于「全部」，会造成歧义）', async () => {
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([trade()]))
    const wrapper = mount(TradesTab, {
      props: props({ accountOptions: ['acc_a'], accountMeta: [meta()] }),
    })
    await flushPromises()
    await wrapper.find('[aria-controls="td-trade-account-filter"]').trigger('click')

    const box = wrapper.find('[data-test="td-trade-account-filter"] input[type="checkbox"]')
    expect((box.element as HTMLInputElement).disabled).toBe(true)
    await box.trigger('change')
    await flushPromises()

    // 唯一账户被禁用 → 点击不触发重拉（没有新的请求）
    expect(tdApi.getTrades).toHaveBeenCalledTimes(1)
    wrapper.unmount()
  })

  it('多账户时允许取消（禁用规则只作用于「唯一生效账户」）', async () => {
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([trade()]))
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()
    await wrapper.find('[aria-controls="td-trade-account-filter"]').trigger('click')

    const boxes = wrapper.findAll('[data-test="td-trade-account-filter"] input[type="checkbox"]')
    expect(boxes.every(box => (box.element as HTMLInputElement).disabled)).toBe(false)
    wrapper.unmount()
  })

  it('切换交易日（props.date 变化）→ 新作用域丢游标从首页重拉', async () => {
    vi.mocked(tdApi.getTrades).mockResolvedValueOnce(
      listResponse([trade()], { next_cursor: 'c1' }))
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()

    vi.mocked(tdApi.getTrades).mockResolvedValueOnce(
      listResponse([trade({ trade_id: 't9', date: '20261008' })]))
    await wrapper.setProps({ date: '20261008' })
    await flushPromises()

    expect(tdApi.getTrades).toHaveBeenLastCalledWith({
      limit: 200,
      date: '20261008',
      accounts: undefined,
    })
    // #793：交易日文字行已移除，新作用域的日期改由首列（日期列）呈现
    expect(wrapper.find('.td-trades__meta').exists()).toBe(false)
    expect(wrapper.text()).not.toContain('交易日 2026-10-08')
    expect(wrapper.find('.stub-row .td-trade__col--date').text()).toBe('2026-10-08')
    wrapper.unmount()
  })

  // ===== 双击语义的唯一性（#556）=====
  // 同一页面（交易数据页）里出现了两张表：委托 tab 双击 = 撤单，成交 tab 双击**不做任何事**。
  // 成交是既成事实，双击它只能意味着「撤原单」，那是容易误操作的语义，因此刻意不给动作。

  it('双击成交行不做任何动作（不打开撤单对话框，行也不可聚焦）', async () => {
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([trade({ trade_id: 'T1' })]))
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()

    const rowEl = wrapper.find('.td-trade')
    expect(rowEl.exists()).toBe(true)
    // 不可聚焦 = 不存在「按 Enter 也做点什么」的暗示
    expect(rowEl.attributes('tabindex')).toBeUndefined()

    await rowEl.trigger('dblclick')
    await nextTick()

    expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="cancel-order-submit"]').exists()).toBe(false)
    wrapper.unmount()
  })

  // ===== WS 隔离（#737 AC：委托/成交 tab 不再注册/消费 WS）=====
  // 本仓**没有页面级 registerHandler 入口**：WS 注册集中在 main.ts import 的模块级
  // `composables/wsHandlers.ts`（全局、喂仪表盘实时 store）。所以「不注册」无法用
  // `registered.has(...)` 直接断言（那两个 type 为仪表盘注册着，恒真恒假都没意义）；
  // 替代判据 = 本组件不实例化实时 store + 历史实例无 eventType（store 层 no-op 用例见
  // tdListStore.spec）+ 下面的端到端隔离：实时事件改变实时 store，但本列表行与请求数不变。

  it('实时 store 收到 td_trade_report 不影响历史列表、也不触发重拉（两套实例隔离）', async () => {
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([trade({ trade_id: 't1', seq: 1 })]))
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()

    // 模拟 wsHandlers 把实时事件投给实时 store（与仪表盘同一条链路）
    const realtime = useTdTradesStore()
    realtime.applyTradeEvent(trade({ trade_id: 't2', seq: 2, sort_key: 'k-t2' }))
    await vi.advanceTimersByTimeAsync(TD_BATCH_INTERVAL_MS)
    await nextTick()

    // 实时 store（仪表盘口径）收到；历史 tab 的列表与请求都没变
    expect(realtime.rows).toHaveLength(1)
    expect(tdApi.getTrades).toHaveBeenCalledTimes(1)
    expect(wrapper.findAll('.stub-row')).toHaveLength(1)
    expect(wrapper.find('[data-test="td-new-rows-bubble"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('卸载时清理 store 定时器（离开页面后不再请求）', async () => {
    vi.mocked(tdApi.getTrades).mockResolvedValue({ available: false, reason: 'busy' })
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()
    expect(tdApi.getTrades).toHaveBeenCalledTimes(1)

    wrapper.unmount()
    await vi.advanceTimersByTimeAsync(60_000)

    expect(tdApi.getTrades).toHaveBeenCalledTimes(1)
  })

  // ===== 导出 / 复制（#740：导出全部筛选结果 CSV + 复制选中行 TSV）=====

  describe('导出与复制（#740）', () => {

    let download: DownloadStub | null = null

    beforeEach(() => {
      // 列状态对象在 setup 期经 useBreakpoint 读 matchMedia（jsdom 没有该 API）
      installViewport(1024)
    })

    /** 安装下载桩（五个 tab 的导出用例共用同一实现，见 exportTestHelpers） */
    function stubDownload(): DownloadStub {
      download = installDownloadStub()
      return download
    }

    afterEach(() => {
      download?.restore()
      download = null
      restoreClipboard()
      vi.restoreAllMocks()
      vi.unstubAllGlobals()
      localStorage.clear()
    })

    it('导出 CSV：按游标拉全量（limit=1000，不是只导已加载页），文件名/中文表头/全部行齐备', async () => {
      // FileReader 在假定时器下不可靠：本用例用真实定时器
      vi.useRealTimers()
      const download = stubDownload()
      // 账户起名后，导出里「账户名称」= 展示名、「账户 ID」= 行内 id（两列不是同一个值）
      useTdAccountsStore().applyTdConfig('dztd_ctp', {
        qry_min_interval_ms: 1100,
        accounts: [{ account_id: 'acc_a', account_name: '主账户', enabled: true, ext: { broker_id: '9999', password: '****' } }],
        ext: {},
      })
      vi.mocked(tdApi.getTrades).mockImplementation(async (query = {}) => {
        if (query.limit !== 1000) return listResponse([trade({ trade_id: 't1' })])
        if (query.cursor === undefined) {
          return listResponse(
            [trade({ trade_id: 't1' }), trade({ trade_id: 't2' })],
            { next_cursor: 'c1' },
          )
        }
        return listResponse([trade({ trade_id: 't3' })])
      })
      const wrapper = mount(TradesTab, { props: LIST_PROPS })
      await flushPromises()
      await wrapper.find('[data-test="td-export-start"]').trigger('click')
      await flushPromises()

      const exportQueries = vi.mocked(tdApi.getTrades).mock.calls
        .map(call => call[0])
        .filter(query => query?.limit === 1000)
      expect(exportQueries).toEqual([
        { limit: 1000, date: SELECTED_DAY, accounts: undefined },
        { limit: 1000, cursor: 'c1', date: SELECTED_DAY, accounts: undefined },
      ])
      expect(download.blobs).toHaveLength(1)
      expect(download.filename()).toMatch(/^成交-20261009-\d{8}-\d{6}\.csv$/)
      const csv = await readCsvBlob(download.blobs[0]!)
      // 导出映射：列 = 当前生效顺序的全列（默认态 = 声明顺序），标签直接取列数组；3 行数据（跨两页）。
      // 这条字面量断言同时钉住「导出映射逐列都有取值函数」——任一列漏写会在 setup 期抛错（见
      // 组件内 `void EXPORT_COLUMNS.value` 的挂载期校验），本行再钉住中文标签与顺序。
      expect(csv).toContain('日期,时间,账户名称,账户 ID,合约,交易所,方向,开平,价格,数量,成交编号,委托号,策略ID')
      // #848：两列相邻且名称在前（导出顺序 = 表格列顺序）
      expect(csv).toContain('账户名称,账户 ID')
      // #848：两列的**单元格值**分别取展示名与行内 account_id（ID 列不得是名称/空字段）
      expect(csv).toContain('主账户,acc_a')
      // #858 加强：#848 起已有「CSV 首行 = DOM 表头逐字」的 toEqual（模板行与导出映射漂移能红），
      // 但列数没被钉住；现在再加 toHaveLength(13)，列被漏进 / 漏出导出时也会红——模板行
      // （visibleColumns）/ 导出映射（orderedColumns）/ 本断言三处任一漂移都会被抓住。
      const domLabels = wrapper.findAll('.td-trades__header .td-trade__col--head')
        .map(cell => cell.text())
      const csvLabels = csv.replace(/^\uFEFF/, '').split('\r\n')[0]!.split(',')
      expect(csvLabels).toEqual(domLabels)
      expect(csvLabels).toHaveLength(13)
      expect(csv.split('\r\n').filter(Boolean)).toHaveLength(4)
      expect(csv).toContain('rb2601')
      // 完成后回到 idle：进度提示消失、提示成功
      expect(wrapper.find('[data-test="td-export-progress"]').exists()).toBe(false)
      expect(wrapper.get('[data-test="td-export-result"]').text()).toBe('已导出 3 行')
      wrapper.unmount()
    })

    it('导出范围跟随当前账户筛选（accounts 参数 = 生效筛选，不是全部）', async () => {
      vi.useRealTimers()
      stubDownload()
      vi.mocked(tdApi.getTrades).mockImplementation(async (query = {}) => {
        if (query.limit === 1000) return listResponse([trade({ trade_id: 't1', account_id: 'acc_b' })])
        return listResponse([trade({ trade_id: 't1' })])
      })
      const wrapper = mount(TradesTab, { props: LIST_PROPS })
      await flushPromises()
      // 取消勾选 acc_a → 生效筛选只剩 acc_b
      await wrapper.find('[aria-controls="td-trade-account-filter"]').trigger('click')
      const boxes = wrapper.findAll('[data-test="td-trade-account-filter"] input[type="checkbox"]')
      await boxes[0]!.trigger('change')
      await flushPromises()

      await wrapper.find('[data-test="td-export-start"]').trigger('click')
      await flushPromises()
      expect(vi.mocked(tdApi.getTrades)).toHaveBeenLastCalledWith({
        limit: 1000,
        date: SELECTED_DAY,
        accounts: ['acc_b'],
      })
      wrapper.unmount()
    })

    it('导出一页后显示「已拉 N 行」进度，取消则不生成文件（且不报成功）', async () => {
      const download = stubDownload()
      let resolveSecond: ((value: Awaited<ReturnType<typeof tdApi.getTrades>>) => void) | null = null
      vi.mocked(tdApi.getTrades).mockImplementation(async (query = {}) => {
        if (query.limit !== 1000) return listResponse([trade({ trade_id: 't1' })])
        if (query.cursor === undefined) {
          return listResponse([trade({ trade_id: 't1' })], { next_cursor: 'c1' })
        }
        return new Promise(resolve => { resolveSecond = resolve })
      })
      const wrapper = mount(TradesTab, { props: LIST_PROPS })
      await flushPromises()
      await wrapper.find('[data-test="td-export-start"]').trigger('click')
      await flushPromises()

      const progress = wrapper.get('[data-test="td-export-progress"]')
      expect(progress.text()).toContain('已拉 1 行')
      expect(wrapper.find('[data-test="td-export-start"]').exists()).toBe(false)

      await wrapper.find('[data-test="td-export-cancel"]').trigger('click')
      resolveSecond!(listResponse([trade({ trade_id: 't2' })]))
      await flushPromises()

      expect(download.blobs).toHaveLength(0)
      expect(wrapper.find('[data-test="td-export-progress"]').exists()).toBe(false)
      expect(wrapper.find('[data-test="td-export-error"]').exists()).toBe(false)
      expect(wrapper.get('[data-test="td-export-result"]').text())
        .toBe('已取消导出（已拉 2 行，未生成文件）')
      wrapper.unmount()
    })

    it('导出失败可见且文案不说成成功（降级与网络失败两条路径）', async () => {
      vi.mocked(tdApi.getTrades).mockImplementation(async (query = {}) => {
        if (query.limit === 1000) return { available: false, reason: 'busy' }
        return listResponse([trade({ trade_id: 't1' })])
      })
      const wrapper = mount(TradesTab, { props: LIST_PROPS })
      await flushPromises()
      await wrapper.find('[data-test="td-export-start"]').trigger('click')
      await flushPromises()

      const error = wrapper.get('[data-test="td-export-error"]')
      expect(error.text()).toBe('导出失败：交易库繁忙')
      expect(error.attributes('role')).toBe('alert')
      let messages = useToastStore().items.map(item => item.message)
      expect(messages).toContain('导出失败：交易库繁忙')
      expect(wrapper.find('[data-test="td-export-result"]').exists()).toBe(false)

      // 网络失败同样可见；错误文案不被上一条覆盖成「成功」
      vi.mocked(tdApi.getTrades).mockImplementation(async (query = {}) => {
        if (query.limit === 1000) throw new Error('网络错误')
        return listResponse([trade({ trade_id: 't1' })])
      })
      await wrapper.find('[data-test="td-export-start"]').trigger('click')
      await flushPromises()
      expect(wrapper.get('[data-test="td-export-error"]').text()).toBe('导出失败：网络错误')
      messages = useToastStore().items.map(item => item.message)
      expect(messages).toContain('导出失败：网络错误')
      expect(wrapper.find('[data-test="td-export-result"]').exists()).toBe(false)
      wrapper.unmount()
    })

    it('复制选中行：无选中禁用；选中后输出带中文表头的 TSV 并提示成功', async () => {
      const writeText = vi.fn(async (_text: string) => true)
      installClipboardStub({ writeText })
      vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([
        trade({ trade_id: 't1' }),
        trade({ trade_id: 't2' }),
      ]))
      const wrapper = mount(TradesTab, { props: LIST_PROPS })
      await flushPromises()

      const copyButton = () => wrapper.get('[data-test="td-copy-selected"]')
      expect(copyButton().attributes('disabled')).toBeDefined()
      const boxes = wrapper.findAll('[data-test="td-trade-select"]')
      expect(boxes).toHaveLength(2)

      await boxes[0]!.trigger('change')
      expect(copyButton().attributes('disabled')).toBeUndefined()
      expect(copyButton().text()).toContain('1')
      await copyButton().trigger('click')
      await flushPromises()

      expect(writeText).toHaveBeenCalledTimes(1)
      const text = writeText.mock.calls[0]![0] as string
      expect(text.split('\r\n')[0]).toBe('日期\t时间\t账户名称\t账户 ID\t合约\t交易所\t方向\t开平\t价格\t数量\t成交编号\t委托号\t策略ID')
      expect(text.split('\r\n')[1]).toContain('rb2601')
      expect(text.split('\r\n')).toHaveLength(2)
      expect(wrapper.get('[data-test="td-export-result"]').text()).toBe('已复制 1 行')
      wrapper.unmount()
    })

    it('表头复选框全选已加载行 / 再点取消全选', async () => {
      vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([
        trade({ trade_id: 't1' }),
        trade({ trade_id: 't2' }),
      ]))
      const wrapper = mount(TradesTab, { props: LIST_PROPS })
      await flushPromises()
      const selectAll = () => wrapper.get('[data-test="td-trades-select-all"]')
      const checkedCount = () => wrapper
        .findAll('[data-test="td-trade-select"]')
        .filter(box => (box.element as HTMLInputElement).checked).length

      await selectAll().trigger('change')
      expect(checkedCount()).toBe(2)
      expect(wrapper.get('[data-test="td-copy-selected"]').text()).toContain('2')
      await selectAll().trigger('change')
      expect(checkedCount()).toBe(0)
      expect(wrapper.get('[data-test="td-copy-selected"]').attributes('disabled')).toBeDefined()
      wrapper.unmount()
    })

    it('成交编号去定长空格只影响展示：单元格 / CSV 显示 trim 值，data-trade-id 仍是原始值', async () => {
      // 某交易所的 trade_id 是定长字段（实测 6 个前导空格）：展示层去掉，业务键 / 行属性保留原值
      vi.useRealTimers()
      const download = stubDownload()
      const padded = trade({ trade_id: '      12345' })
      vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([padded]))
      const wrapper = mount(TradesTab, { props: LIST_PROPS })
      await flushPromises()

      expect(wrapper.find('.stub-row .td-trade__col--trade-id').text()).toBe('12345')
      // 证明只改展示：行属性仍是未 trim 的原始值（业务键用它）
      expect(wrapper.find('.stub-row').attributes('data-trade-id')).toBe('      12345')

      await wrapper.find('[data-test="td-export-start"]').trigger('click')
      await flushPromises()
      expect(download.blobs).toHaveLength(1)
      const csv = await readCsvBlob(download.blobs[0]!)
      expect(csv).toContain('12345')
      expect(csv).not.toContain('      12345')
      wrapper.unmount()
    })
  })
})

// ===== #858：成交表接入列状态机制（同一入口 + 同一面板，与委托表零复制）=====
describe('TradesTab（#858 列状态：同一入口 + 同一面板）', () => {
  /** 声明顺序（= 默认生效顺序） */
  const DEFAULT_KEYS = [
    'date', 'time', 'account', 'accountId', 'instrument', 'exchange', 'direction',
    'effect', 'price', 'volume', 'tradeId', 'orderId', 'strategy',
  ]

  /** 价格上移一位后的生效顺序 */
  const PRICE_UP_KEYS = [
    'date', 'time', 'account', 'accountId', 'instrument', 'exchange', 'direction',
    'price', 'effect', 'volume', 'tradeId', 'orderId', 'strategy',
  ]

  let download: DownloadStub | null = null

  beforeEach(() => {
    setActivePinia(createPinia())
    __resetTdBatchSchedulerForTests()
    vi.useFakeTimers()
    vi.resetAllMocks()
    localStorage.clear()
    installViewport(1024)
  })
  afterEach(() => {
    download?.restore()
    download = null
    vi.useRealTimers()
    __resetTdBatchSchedulerForTests()
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  async function openColumnSettings(wrapper: ReturnType<typeof mount>): Promise<void> {
    await wrapper.get('[data-test="td-open-column-settings"]').trigger('click')
  }

  /** 数据行单元格的 flex order（数据行逐列硬编码：第 i 个单元格对应 DEFAULT_KEYS[i]） */
  function rowCellOrders(wrapper: ReturnType<typeof mount>): string[] {
    return wrapper.find('.stub-row')
      .findAll('.td-trade__col')
      .filter(cell => !cell.classes().includes('td-trade__col--select'))
      .map(cell => (cell.element as HTMLElement).style.order)
  }

  function headerOrders(wrapper: ReturnType<typeof mount>): string[] {
    return wrapper.findAll('.td-trades__header .td-trade__col--head')
      .map(cell => (cell.element as HTMLElement).style.order)
  }

  function storedTradesState(): Record<string, unknown> {
    return JSON.parse(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}')['trading-data:trades']
  }

  it('工具条「列」按钮打开对话框：面板行 = 生效顺序的全部列（含隐藏列）', async () => {
    const wrapper = await mountLoaded()
    expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)

    await openColumnSettings(wrapper)
    expect(bodyDom().get('.ds-dialog__title').text()).toBe('列设置')
    // 面板共 13 行，行顺序 = 生效顺序（= 表头顺序）
    expect(dialogColumnKeys()).toEqual(DEFAULT_KEYS)
    expect(bodyDom().findAll('[data-test^="td-column-row-"]')).toHaveLength(13)
    expect(dialogColumnKeys()).toEqual(headerColumnKeys(wrapper))

    await bodyDom().get('[data-test="td-column-settings-close"]').trigger('click')
    expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('取消勾选一列 → 表头与数据行立即不渲染；面板仍列出该列（否则勾不回来）', async () => {
    const wrapper = await mountLoaded()
    await openColumnSettings(wrapper)

    await bodyDom().get('[data-test="td-column-visible-time"]').trigger('change')
    await nextTick()
    expect(wrapper.find('.td-trades__header .td-trade__col--time').exists()).toBe(false)
    const timeCell = wrapper.find('.stub-row .td-trade__col--time').element as HTMLElement
    expect(timeCell.style.display).toBe('none')
    // 面板行仍在（含隐藏列），否则用户没有任何入口把它勾回来
    expect(bodyDom().find('[data-test="td-column-row-time"]').exists()).toBe(true)
    // 一次读写：顺序（含隐藏列）与显隐在同一个状态对象里
    expect(storedTradesState()).toMatchObject({
      version: TABLE_COLUMN_STATE_VERSION,
      order: DEFAULT_KEYS,
    })
    expect((storedTradesState().visible as string[])).not.toContain('time')

    // 勾回：表头与数据行立即恢复
    await bodyDom().get('[data-test="td-column-visible-time"]').trigger('change')
    await nextTick()
    expect(wrapper.find('.td-trades__header .td-trade__col--time').exists()).toBe(true)
    expect((wrapper.find('.stub-row .td-trade__col--time').element as HTMLElement).style.display)
      .not.toBe('none')
    wrapper.unmount()
  })

  it('上移 / 下移：表头、数据行 flex order、面板行顺序三处同步（隐藏列也参与排序）', async () => {
    const wrapper = await mountLoaded()
    await openColumnSettings(wrapper)

    await bodyDom().get('[data-test="td-column-up-price"]').trigger('click')
    await nextTick()
    expect(dialogColumnKeys()).toEqual(PRICE_UP_KEYS)
    expect(headerColumnKeys(wrapper)).toEqual(PRICE_UP_KEYS)
    // 数据行 DOM 不重排（逐列硬编码），视觉顺序靠 flex order：第 i 个硬编码单元格的 order
    // 必须等于它在生效顺序里的位置（+1 给行选择列让位）
    expect(rowCellOrders(wrapper)).toEqual(
      DEFAULT_KEYS.map(key => String(PRICE_UP_KEYS.indexOf(key) + 1)),
    )
    expect(headerOrders(wrapper)).toEqual(
      Array.from({ length: 13 }, (_, index) => String(index + 1)),
    )

    // 下移回原位：三处一起回到默认顺序
    await bodyDom().get('[data-test="td-column-down-price"]').trigger('click')
    await nextTick()
    expect(dialogColumnKeys()).toEqual(DEFAULT_KEYS)
    expect(headerColumnKeys(wrapper)).toEqual(DEFAULT_KEYS)
    wrapper.unmount()
  })

  it('导出列顺序跟随生效顺序，且隐藏列仍在导出里（恒为全列）', async () => {
    vi.useRealTimers()
    download = installDownloadStub()
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([trade({ trade_id: 't1' })]))
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()

    await openColumnSettings(wrapper)
    await bodyDom().get('[data-test="td-column-visible-time"]').trigger('change')
    await bodyDom().get('[data-test="td-column-up-price"]').trigger('click')
    await nextTick()

    await wrapper.find('[data-test="td-export-start"]').trigger('click')
    await flushPromises()
    expect(download.blobs).toHaveLength(1)
    const csv = await readCsvBlob(download.blobs[0]!)
    const labels = csv.replace(/^\uFEFF/, '').split('\r\n')[0]!.split(',')
    // 顺序 = 生效顺序（价格已上移到方向之后）；恒 13 列（被隐藏的「时间」仍在导出里）
    expect(labels).toEqual([
      '日期', '时间', '账户名称', '账户 ID', '合约', '交易所', '方向',
      '价格', '开平', '数量', '成交编号', '委托号', '策略ID',
    ])
    expect(labels).toHaveLength(13)
    wrapper.unmount()
  })

  it('恢复默认：直接执行（无二次确认）+ toast 撤销入口可回到恢复前状态', async () => {
    const wrapper = await mountLoaded()
    await openColumnSettings(wrapper)
    await bodyDom().get('[data-test="td-column-visible-time"]').trigger('change')
    await bodyDom().get('[data-test="td-column-up-price"]').trigger('click')
    await nextTick()
    const previousKeys = dialogColumnKeys()
    expect(wrapper.find('.td-trades__header .td-trade__col--time').exists()).toBe(false)

    await bodyDom().get('[data-test="td-column-restore-defaults"]').trigger('click')
    await nextTick()
    // 直接执行：面板仍只有这一层对话框（没有确认弹窗），状态已回默认
    expect(bodyDom().findAll('[role="dialog"]')).toHaveLength(1)
    expect(dialogColumnKeys()).toEqual(DEFAULT_KEYS)
    expect(wrapper.find('.td-trades__header .td-trade__col--time').exists()).toBe(true)
    expect(storedTradesState()).toMatchObject({ order: DEFAULT_KEYS, visible: DEFAULT_KEYS })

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
    expect(wrapper.find('.td-trades__header .td-trade__col--time').exists()).toBe(false)
    expect(toast.items).toHaveLength(0)
    wrapper.unmount()
  })
})

// ===== #793：表格可横滚 + 每列显式 px 宽度 + 拖拽 / 键盘改宽持久化 =====
describe('TradesTab（#793 列宽与横向滚动）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    __resetTdBatchSchedulerForTests()
    vi.useFakeTimers()
    vi.resetAllMocks()
    localStorage.clear()
    installViewport(1024)
  })
  afterEach(() => {
    vi.useRealTimers()
    __resetTdBatchSchedulerForTests()
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  /** 日期列表头当前宽度（px）：拖拽 / 键盘改宽的唯一观测量 */
  function dateHeaderWidth(root: Element): number {
    const cell = root.querySelector('.td-trades__header .td-trade__col--date') as HTMLElement | null
    expect(cell, '缺少日期列表头').not.toBeNull()
    return Number.parseFloat(cell!.style.width)
  }

  it('表头与数据行在同一个横向滚动容器内，x 轴由容器承担', async () => {
    const wrapper = await mountLoaded()

    const scroll = wrapper.find('[data-test="td-trades-grid-scroll"]')
    expect(scroll.exists()).toBe(true)
    const header = wrapper.find('.td-trades__header')
    const firstRow = wrapper.find('.stub-row')
    expect(header.exists()).toBe(true)
    expect(firstRow.exists()).toBe(true)
    // 表头与数据行同属一个滚动上下文（不是两个各自横滚的兄弟区）
    expect(scroll.element.contains(header.element)).toBe(true)
    expect(scroll.element.contains(firstRow.element)).toBe(true)
    expect(wrapper.findAll('[data-test="td-trades-grid-scroll"]')).toHaveLength(1)

    // jsdom 不注入 scoped 样式：横滚容器与内容宽度只做规则文本断言（同 DataView.spec.ts）
    const scrollRule = styleRuleBody('.td-trades__scroll')
    expect(scrollRule).toContain('overflow-x: auto')
    expect(scrollRule).toContain('overflow-y: hidden')
    const gridRule = styleRuleBody('.td-trades__grid')
    expect(gridRule).toContain('width: max-content')
    expect(gridRule).toContain('min-width: 100%')
    wrapper.unmount()
  })

  it('每列有显式 px 宽度（表头与数据行逐列同宽）', async () => {
    const wrapper = await mountLoaded()

    const headers = wrapper.findAll('.td-trades__header .td-trade__col--head')
    const rowCells = wrapper
      .find('.stub-row')
      .findAll('.td-trade__col')
      .filter(cell => !cell.classes().includes('td-trade__col--select'))
    // COLUMNS 全量 13 列（#848 账户拆两列；行选择列没有列宽，不计入）
    expect(headers).toHaveLength(13)
    expect(rowCells).toHaveLength(13)

    const widths = (cells: { element: Element }[]): string[] =>
      cells.map(cell => (cell.element as HTMLElement).style.width)
    for (const width of [...widths(headers), ...widths(rowCells)]) {
      expect(width).toMatch(/^\d+px$/)
    }
    // 表头与数据行共用同一份 widthOf：逐列宽度必须相等，否则列错位
    expect(widths(rowCells)).toEqual(widths(headers))
    wrapper.unmount()
  })

  it('窄屏（<768）与宽屏一致渲染账户 ID 列（不再声明 hiddenBelow）；导出恒全列（见导出用例）', async () => {
    // 宽屏（1024）
    const wide = await mountLoaded()
    expect(wide.find('.td-trades__header .td-trade__col--account-id').exists()).toBe(true)
    const wideCell = wide.find('.stub-row .td-trade__col--account-id').element as HTMLElement
    expect(wideCell.style.display).not.toBe('none')
    const wideKeys = headerColumnKeys(wide)
    expect(wideKeys).toHaveLength(13)
    wide.unmount()

    // 窄屏（500）：#1233 起五表账户 ID 列不再声明 hiddenBelow，任何宽度都渲染账户名称 + 账户 ID 两列，
    // 表头列数 / 顺序与宽屏一致
    installViewport(500)
    const narrow = await mountLoaded()
    expect(narrow.find('.td-trades__header .td-trade__col--account-id').exists()).toBe(true)
    expect(narrow.find('.td-trades__header .td-trade__col--account').exists()).toBe(true)
    const idCell = narrow.find('.stub-row .td-trade__col--account-id').element as HTMLElement
    expect(idCell.textContent).toBe('acc_a')
    expect(idCell.style.display).not.toBe('none')
    const nameCell = narrow.find('.stub-row .td-trade__col--account').element as HTMLElement
    expect(nameCell.style.display).not.toBe('none')
    // 表头列数与顺序和宽屏完全一致（账户名称、账户 ID 都在）
    expect(headerColumnKeys(narrow)).toEqual(wideKeys)
    expect(headerColumnKeys(narrow)).toContain('account')
    expect(headerColumnKeys(narrow)).toContain('accountId')
    narrow.unmount()
  })

  it('拖拽表头右边界改宽：松手后按「页面标识 + 列 key」写入列状态对象，重挂载后保持', async () => {
    const wrapper = await mountLoaded()
    const startWidth = dateHeaderWidth(wrapper.element)
    const resizer = wrapper.find('[data-test="td-trades-resize-date"]')
    expect(resizer.exists()).toBe(true)

    // 按下手柄（真实 MouseEvent：handler 读 clientX / button）
    resizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 160 }))
    await nextTick()
    expect(dateHeaderWidth(wrapper.element)).toBe(startWidth + 60)
    // 拖动中不写存储（mouseup 才落盘）
    expect(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY)).toBeNull()
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBeNull()

    window.dispatchEvent(new MouseEvent('mouseup'))
    // 机制 #854、本表 #858 接入：列宽并入列状态对象（与顺序 / 显隐同一份、同一版本号），不再写旧列宽键。
    // 比原来强在哪：原来只断言旧键内容 = `{页面: {列: 宽}}`；现在断言新键的**完整结构**
    // （version + widths），并额外钉住「同一对象里 order / visible 仍是 13 列全量」（拖宽不得
    // 动顺序与显隐）与「旧键仍为 null」（两套持久化不并存）。
    expect(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY)).toBeNull()
    const saved = JSON.parse(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}')
    expect(saved['trading-data:trades']).toMatchObject({
      version: TABLE_COLUMN_STATE_VERSION,
      widths: { date: startWidth + 60 },
    })
    expect(saved['trading-data:trades'].order).toHaveLength(13)
    expect(saved['trading-data:trades'].visible).toHaveLength(13)
    wrapper.unmount()

    // 重挂载（= 刷新页面）：列宽来自持久化覆盖
    const refreshed = await mountLoaded()
    expect(dateHeaderWidth(refreshed.element)).toBe(startWidth + 60)

    // 键盘 ArrowRight 微调 +16px 并立即持久化（拖拽的无障碍等价入口）
    await refreshed.find('[data-test="td-trades-resize-date"]').trigger('keydown', { key: 'ArrowRight' })
    await nextTick()
    expect(dateHeaderWidth(refreshed.element)).toBe(startWidth + 76)
    expect(JSON.parse(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}')).toMatchObject({
      'trading-data:trades': { widths: { date: startWidth + 76 } },
    })
    refreshed.unmount()
  })
})

// ===== #1176：成交表接入共享列宽引擎（已加载行测宽 / 截断 title / 双击重置 / 选择列固定）=====
describe('TradesTab（#1176 列宽引擎：已加载行测宽 / 截断 title / 双击重置 / 选择列固定）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    __resetTdBatchSchedulerForTests()
    vi.useFakeTimers()
    vi.resetAllMocks()
    scrollToItem.mockClear()
    localStorage.clear()
    installViewport(1024)
  })
  afterEach(() => {
    vi.useRealTimers()
    __resetTdBatchSchedulerForTests()
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  /** 当前 localStorage 里成交页的宽度覆盖（key → px；无状态 = 空对象） */
  function storedTradesWidths(): Record<string, number> {
    const stored = JSON.parse(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}')
    return (stored['trading-data:trades']?.widths ?? {}) as Record<string, number>
  }

  /** 表头 / 数据行某列当前生效宽度（px，来自行内 style） */
  function cellWidth(root: Element, selector: string): number {
    const cell = root.querySelector(selector) as HTMLElement | null
    expect(cell, `缺少单元格 ${selector}`).not.toBeNull()
    return Number.parseFloat(cell!.style.width)
  }

  it('默认宽按已加载行内容实测：40 字符策略 344px、80 字符策略夹到 640px（表头与数据行同宽）', async () => {
    // 40 个 ASCII 字符 = 40 × 8px；+24 内边距 = 344px（表头 42 不占优）
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([
      trade({ trade_id: 't1', strategy_id: 's'.repeat(40) }),
    ]))
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()

    expect(cellWidth(wrapper.element, '.td-trades__header .td-trade__col--strategy')).toBe(344)
    expect(cellWidth(wrapper.element, '.stub-row .td-trade__col--strategy')).toBe(344)
    // 同源口径：日期列 max(表头 26, 行内容 80) + 24 = 104
    expect(cellWidth(wrapper.element, '.td-trades__header .td-trade__col--date')).toBe(104)
    wrapper.unmount()

    // 80 个 ASCII 字符 = 640px；+24 = 664px → 夹到上限 640px
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([
      trade({ trade_id: 't1', strategy_id: 's'.repeat(80) }),
    ]))
    const clamped = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()
    expect(cellWidth(clamped.element, '.td-trades__header .td-trade__col--strategy')).toBe(640)
    expect(cellWidth(clamped.element, '.stub-row .td-trade__col--strategy')).toBe(640)
    clamped.unmount()
  })

  it('超 640 截断的数据单元格挂 title 全文；未截断 / 短值列无多余 title', async () => {
    const longStrategy = 's'.repeat(80)
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([
      trade({ trade_id: 't1', strategy_id: longStrategy }),
    ]))
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()

    // 640px 上限下引擎测宽 640px > 列宽 − 24（616px，引擎截断阈值）→ 判截断，title = 展示全文
    expect(wrapper.get('.stub-row .td-trade__col--strategy').attributes('title')).toBe(longStrategy)
    // 短值列未截断 → 无 title（旧实现的无条件 title 也一并去掉，避免压掉行级 title）
    for (const selector of [
      '.td-trade__col--date',
      '.td-trade__col--exchange',
      '.td-trade__col--instrument',
      '.td-trade__col--trade-id',
    ]) {
      expect(wrapper.get(`.stub-row ${selector}`).attributes('title')).toBeUndefined()
    }
    wrapper.unmount()

    // 40 字符策略：列宽 344px，引擎测宽 320px = 344 - 24（恰好不判截断）→ 无 title
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([
      trade({ trade_id: 't1', strategy_id: 's'.repeat(40) }),
    ]))
    const notTruncated = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()
    expect(notTruncated.get('.stub-row .td-trade__col--strategy').attributes('title')).toBeUndefined()
    notTruncated.unmount()

    // 合约列截断时保留既有 `合约 · 交易所` 悬停信息
    const longInstrument = 'i'.repeat(80)
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([
      trade({ trade_id: 't1', instrument_id: longInstrument, exchange_id: 'SHFE' }),
    ]))
    const longInstrumentTab = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()
    expect(longInstrumentTab.get('.stub-row .td-trade__col--instrument').attributes('title'))
      .toBe(`${longInstrument} · SHFE`)
    longInstrumentTab.unmount()
  })

  it('双击列边界清除该列覆盖 → 回到自适应宽度，localStorage widths 清空', async () => {
    const wrapper = await mountLoaded()
    const adaptiveWidth = cellWidth(wrapper.element, '.td-trades__header .td-trade__col--strategy')
    // 策略ID列内容 stg_demo（8 ASCII = 64px）> 表头 42 → 64 + 24 = 88px
    expect(adaptiveWidth).toBe(88)

    const resizer = wrapper.find('[data-test="td-trades-resize-strategy"]')
    await resizer.trigger('keydown', { key: 'ArrowRight' })
    await nextTick()
    expect(cellWidth(wrapper.element, '.td-trades__header .td-trade__col--strategy')).toBe(104)
    expect(storedTradesWidths()).toEqual({ strategy: 104 })

    // 双击同一手柄：清除该列覆盖，回到自适应宽度并立即持久化
    await resizer.trigger('dblclick')
    await nextTick()
    expect(cellWidth(wrapper.element, '.td-trades__header .td-trade__col--strategy')).toBe(adaptiveWidth)
    expect(storedTradesWidths()).toEqual({})
    wrapper.unmount()
  })

  it('用户覆盖不随新数据变化；无覆盖列随新内容自适应', async () => {
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([
      trade({ trade_id: 't1', strategy_id: 'stg_demo', exchange_id: 'SHFE' }),
    ]))
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()

    // 拖拽策略ID列：自适应 88px → 松手覆盖 154px（+66）
    const resizer = wrapper.find('[data-test="td-trades-resize-strategy"]')
    resizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 166 }))
    window.dispatchEvent(new MouseEvent('mouseup'))
    await nextTick()
    expect(cellWidth(wrapper.element, '.td-trades__header .td-trade__col--strategy')).toBe(154)
    // 交易所列此刻按短内容 'SHFE'：max(表头 39, 值 32) + 24 = 63 → 夹下限 64px
    expect(cellWidth(wrapper.element, '.td-trades__header .td-trade__col--exchange')).toBe(64)

    // 新数据（切换交易日重拉）：策略 80 字符（自适应 640）、交易所 30 字符（自适应 264）
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([
      trade({
        trade_id: 't1',
        strategy_id: 's'.repeat(80),
        exchange_id: 'X'.repeat(30),
      }),
    ]))
    await wrapper.setProps({ date: '20261008' })
    await flushPromises()

    // 有覆盖的列保持覆盖值，不被新内容拉宽
    expect(cellWidth(wrapper.element, '.td-trades__header .td-trade__col--strategy')).toBe(154)
    expect(cellWidth(wrapper.element, '.stub-row .td-trade__col--strategy')).toBe(154)
    // 无覆盖列随新内容自适应：30 个 ASCII 字符 240px + 24 = 264px
    expect(cellWidth(wrapper.element, '.td-trades__header .td-trade__col--exchange')).toBe(264)
    wrapper.unmount()
  })

  it('行首选择列固定 24px 不参与：无行内 width、无列宽手柄，CSS flex: 0 0 24px', async () => {
    const wrapper = await mountLoaded()
    const headerSelect = wrapper.get('.td-trades__header .td-trade__col--select')
    const rowSelect = wrapper.get('.stub-row .td-trade__col--select')

    // 不在 COLUMNS / 列状态里 → 无行内宽度，也不是列宽手柄（表头 / 数据行同一固定工具列）
    expect((headerSelect.element as HTMLElement).style.width).toBe('')
    expect((rowSelect.element as HTMLElement).style.width).toBe('')
    expect(headerSelect.find('[data-test^="td-trades-resize-"]').exists()).toBe(false)
    expect(rowSelect.find('[data-test^="td-trades-resize-"]').exists()).toBe(false)
    // 13 个数据列各有手柄，选择列不在其中
    expect(headerColumnKeys(wrapper)).toHaveLength(13)
    expect(headerColumnKeys(wrapper)).not.toContain('select')

    const selectRule = styleRuleBody('.td-trade__col--select')
    expect(selectRule).toContain('flex: 0 0 24px')
    wrapper.unmount()
  })
})

// ===== #1370：行排序（游标分页表走服务端 sort/dir：切换重查并重置游标 / 虚拟列表位置 / 选择）=====
describe('TradesTab 行排序（#1370，服务端 sort/dir）', () => {
  /** 行排序本机存储键的字面值（独立于实现常量做 oracle） */
  const ROW_SORT_STORAGE_KEY = 'dztrader:table-row-sort:v1'
  const PAGE_ID = 'trading-data:trades'
  const TRADE_KEYS = [
    'date', 'time', 'account', 'accountId', 'instrument', 'exchange', 'direction',
    'effect', 'price', 'volume', 'tradeId', 'orderId', 'strategy',
  ] as const
  const TRADE_LABELS: Record<string, string> = {
    date: '日期',
    time: '时间',
    account: '账户名称',
    accountId: '账户 ID',
    instrument: '合约',
    exchange: '交易所',
    direction: '方向',
    effect: '开平',
    price: '价格',
    volume: '数量',
    tradeId: '成交编号',
    orderId: '委托号',
    strategy: '策略ID',
  }
  /** 列 key → 服务端 `sort` 白名单字段（#1370 拍板；账户名称 / 账户 ID 都映射 account_id） */
  const TRADE_SORT_FIELDS: ReadonlyArray<readonly [string, string]> = [
    ['date', 'date'],
    ['time', 'time'],
    ['account', 'account_id'],
    ['accountId', 'account_id'],
    ['instrument', 'instrument_id'],
    ['exchange', 'exchange_id'],
    ['direction', 'direction'],
    ['effect', 'position_effect'],
    ['price', 'price'],
    ['volume', 'volume'],
    ['tradeId', 'trade_id'],
    ['orderId', 'order_id'],
    ['strategy', 'strategy_id'],
  ]
  const BASE_QUERY = { limit: 200, date: SELECTED_DAY, accounts: undefined }

  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    scrollToItem.mockClear()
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

  async function mountTrades(): Promise<ReturnType<typeof mount>> {
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()
    return wrapper
  }

  /** 当前渲染行序（成交编号，来自 stub 行的 data-trade-id） */
  function tradeIds(wrapper: ReturnType<typeof mount>): string[] {
    return wrapper.findAll('.stub-row').map(node => node.attributes('data-trade-id') ?? '')
  }

  /** 表头数据列格（`role="columnheader"`）：由该列排序按钮反查 */
  function headerCellOf(wrapper: ReturnType<typeof mount>, key: string): HTMLElement {
    const button = wrapper.find(`[data-test="td-trades-sort-${key}"]`)
    expect(button.exists(), `缺少 ${key} 的排序按钮`).toBe(true)
    const cell = button.element.closest('[role="columnheader"]')
    expect(cell, `缺少 ${key} 的列头`).not.toBeNull()
    return cell as HTMLElement
  }

  function indicatorOf(wrapper: ReturnType<typeof mount>, key: string): string {
    return wrapper.get(`[data-test="td-trades-sort-${key}"] .ds-sort-header__indicator`).text()
  }

  async function clickSort(wrapper: ReturnType<typeof mount>, key: string): Promise<void> {
    const button = wrapper.find(`[data-test="td-trades-sort-${key}"]`)
    expect(button.exists(), `缺少排序列头 ${key}`).toBe(true)
    await button.trigger('click')
    await flushPromises()
  }

  function lastTradeQuery(): Record<string, unknown> {
    const calls = vi.mocked(tdApi.getTrades).mock.calls
    return calls[calls.length - 1]![0] as unknown as Record<string, unknown>
  }

  /**
   * 默认（无 sort）列表顺序 = `sort_key` 字符串降序（契约 rest §2.9.6）：给 mock 默认响应写入
   * 递减的 sort_key，使 mock 数组顺序即默认列表顺序。
   */
  function defaultRows(rows: TdTradeRow[], startRank = 100): TdTradeRow[] {
    return rows.map((item, index) => ({
      ...item,
      sort_key: `k-${String(startRank - index).padStart(6, '0')}`,
    }))
  }

  /**
   * 服务端按 sort/dir 排序后的响应：sort_key 不随 sort 改变（契约 §2.9.6），这里故意让
   * sort_key 降序 = 数组逆序——若前端不保持服务端行序，会被 store 的 mergeTdRows 重排回逆序。
   */
  function sortedRows(rows: TdTradeRow[]): TdTradeRow[] {
    return rows.map((item, index) => ({
      ...item,
      sort_key: `k-${String(index + 1).padStart(6, '0')}`,
    }))
  }

  it('表头与行 ARIA 上下文：13 个数据列都有共享排序按钮、role=columnheader 且 aria-sort=none；选择列无排序入口', async () => {
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([
      trade({ trade_id: 't1' }),
      trade({ trade_id: 't2' }),
    ]))
    const wrapper = await mountTrades()
    expect(wrapper.get('.td-trades__grid').attributes('role')).toBe('table')
    const header = wrapper.get('.td-trades__header')
    expect(header.attributes('role')).toBe('row')
    expect(wrapper.get('.td-trades__body').attributes('role')).toBe('rowgroup')

    // 行首选择列是工具列：有 role=columnheader，但不可排（无 aria-sort、无排序按钮）
    const select = header.get('.td-trade__col--select')
    expect(select.attributes('role')).toBe('columnheader')
    expect(select.attributes('aria-sort')).toBeUndefined()
    expect(select.find('.ds-sort-header').exists()).toBe(false)
    expect(select.findAll('button')).toHaveLength(0)

    const dataHeaders = header.findAll('.td-trade__col--head')
    expect(dataHeaders).toHaveLength(TRADE_KEYS.length)
    for (const [index, key] of TRADE_KEYS.entries()) {
      const cell = dataHeaders[index]!
      expect(cell.attributes('role')).toBe('columnheader')
      expect(cell.attributes('aria-sort')).toBe('none')
      const sortButton = cell.find(`[data-test="td-trades-sort-${key}"]`)
      expect(sortButton.exists(), `缺少 ${key} 的排序按钮`).toBe(true)
      expect(sortButton.element.tagName).toBe('BUTTON')
      expect(sortButton.classes()).toContain('ds-sort-header')
      expect(sortButton.attributes('type')).toBe('button')
      expect(sortButton.attributes('title')).toBe('点击排序：升序 → 降序 → 默认')
      expect(sortButton.get('.ds-sort-header__label').text()).toBe(TRADE_LABELS[key])
      expect(sortButton.get('.ds-sort-header__indicator').text()).toBe('')
      // 列宽手柄与排序按钮同级：手柄不在按钮内，二者直接挂在列头格下
      const resizer = cell.find(`[data-test="td-trades-resize-${key}"]`)
      expect(resizer.exists()).toBe(true)
      expect(resizer.classes()).toContain('ds-col-resizer')
      expect(sortButton.find('.ds-col-resizer').exists()).toBe(false)
      expect(sortButton.element.parentElement).toBe(cell.element)
      expect(resizer.element.parentElement).toBe(cell.element)
    }
    // 整个表头只有 13 个排序按钮（选择列没有）
    expect(header.findAll('button.ds-sort-header')).toHaveLength(TRADE_KEYS.length)

    // 数据行 / 单元格同样补齐 table 语义；账户名称的 cell 容器不吞掉 TdAccountCell 的按钮语义
    const dataRows = wrapper.findAll('.td-trade')
    expect(dataRows).toHaveLength(2)
    for (const dataRow of dataRows) {
      expect(dataRow.attributes('role')).toBe('row')
      expect(dataRow.findAll('[role="cell"]')).toHaveLength(TRADE_KEYS.length + 1)
      const accountWrap = dataRow.get('.td-trade__cell-role')
      expect(accountWrap.attributes('role')).toBe('cell')
      expect(accountWrap.get('button.td-account-cell').attributes('role')).toBeUndefined()
      expect(accountWrap.get('.td-trade__col--account').element)
        .toBe(accountWrap.get('button.td-account-cell').element)
    }
    wrapper.unmount()
  })

  it('三态循环：asc → desc → 取消；每次切换触发重查且不带 cursor；请求带 sort/dir 并替换渲染行序', async () => {
    vi.mocked(tdApi.getTrades)
      .mockResolvedValueOnce(listResponse(defaultRows([
        trade({ trade_id: 't1', price: 9 }),
        trade({ trade_id: 't2', price: 5 }),
        trade({ trade_id: 't3', price: 1 }),
      ], 10)))
      .mockResolvedValueOnce(listResponse(sortedRows([
        trade({ trade_id: 't3', price: 1 }),
        trade({ trade_id: 't2', price: 5 }),
        trade({ trade_id: 't1', price: 9 }),
      ])))
      .mockResolvedValueOnce(listResponse(sortedRows([
        trade({ trade_id: 't1', price: 9 }),
        trade({ trade_id: 't2', price: 5 }),
        trade({ trade_id: 't3', price: 1 }),
      ])))
      .mockResolvedValueOnce(listResponse(defaultRows([
        trade({ trade_id: 't2' }),
        trade({ trade_id: 't1' }),
        trade({ trade_id: 't3' }),
      ], 10)))
    const wrapper = await mountTrades()
    expect(tradeIds(wrapper)).toEqual(['t1', 't2', 't3'])
    expect(headerCellOf(wrapper, 'price').getAttribute('aria-sort')).toBe('none')
    expect(indicatorOf(wrapper, 'price')).toBe('')

    // 第一次点击：按价格升序重查（新首页请求不带 cursor），渲染服务端返回顺序
    await clickSort(wrapper, 'price')
    expect(tdApi.getTrades).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'price', dir: 'asc' })
    expect(lastTradeQuery()).not.toHaveProperty('cursor')
    expect(headerCellOf(wrapper, 'price').getAttribute('aria-sort')).toBe('ascending')
    expect(indicatorOf(wrapper, 'price')).toBe('▲')
    expect(tradeIds(wrapper)).toEqual(['t3', 't2', 't1'])
    expect(headerCellOf(wrapper, 'volume').getAttribute('aria-sort')).toBe('none')

    // 第二次点击：降序重查（新首页请求不带 cursor）
    await clickSort(wrapper, 'price')
    expect(tdApi.getTrades).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'price', dir: 'desc' })
    expect(lastTradeQuery()).not.toHaveProperty('cursor')
    expect(headerCellOf(wrapper, 'price').getAttribute('aria-sort')).toBe('descending')
    expect(indicatorOf(wrapper, 'price')).toBe('▼')
    expect(tradeIds(wrapper)).toEqual(['t1', 't2', 't3'])

    // 第三次点击：取消回默认序，请求不带 sort / dir，也不带 cursor
    await clickSort(wrapper, 'price')
    const cancelQuery = lastTradeQuery()
    expect(cancelQuery).toEqual(BASE_QUERY)
    expect('sort' in cancelQuery).toBe(false)
    expect('dir' in cancelQuery).toBe(false)
    expect('cursor' in cancelQuery).toBe(false)
    expect(headerCellOf(wrapper, 'price').getAttribute('aria-sort')).toBe('none')
    expect(indicatorOf(wrapper, 'price')).toBe('')
    expect(tradeIds(wrapper)).toEqual(['t2', 't1', 't3'])
    wrapper.unmount()
  })

  it('加载更多后切换排序：新首页请求不带 cursor、旧游标不使用、已选行清空、虚拟列表回顶、渲染新页数据', async () => {
    vi.mocked(tdApi.getTrades)
      .mockResolvedValueOnce(listResponse(defaultRows([
        trade({ trade_id: 't1' }),
        trade({ trade_id: 't2' }),
      ], 10), { next_cursor: 'c1' }))
      .mockResolvedValueOnce(listResponse(defaultRows([trade({ trade_id: 't3' })], 5), { next_cursor: 'c2' }))
      .mockResolvedValueOnce(listResponse(sortedRows([
        trade({ trade_id: 't4', price: 1 }),
        trade({ trade_id: 't5', price: 2 }),
      ]), { next_cursor: null }))
    const wrapper = await mountTrades()
    expect(tdApi.getTrades).toHaveBeenCalledTimes(1)

    // 先翻到第二页（带旧游标 c1）
    await wrapper.get('[data-test="stub-scroll-end"]').trigger('click')
    await flushPromises()
    expect(tdApi.getTrades).toHaveBeenLastCalledWith({ ...BASE_QUERY, cursor: 'c1' })
    expect(tradeIds(wrapper)).toEqual(['t1', 't2', 't3'])

    // 选中一行
    const firstCheckbox = wrapper.find('[data-test="td-trade-select"]')
    expect((firstCheckbox.element as HTMLInputElement).checked).toBe(false)
    await firstCheckbox.trigger('change')
    await nextTick()
    expect((firstCheckbox.element as HTMLInputElement).checked).toBe(true)
    scrollToItem.mockClear()

    // 切换排序：清选择 + 虚拟列表回顶 + resetAndReload（不带旧游标）
    await clickSort(wrapper, 'price')
    expect(tdApi.getTrades).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'price', dir: 'asc' })
    expect(lastTradeQuery()).not.toHaveProperty('cursor')
    expect(scrollToItem).toHaveBeenCalledWith(0)
    expect(tradeIds(wrapper)).toEqual(['t4', 't5'])
    expect(wrapper.findAll('[data-test="td-trade-select"]')
      .every(box => !(box.element as HTMLInputElement).checked)).toBe(true)

    // 新首页 next_cursor=null：再次滚到底不使用旧游标 c2 / 不追加旧页数据
    const callsAfterSort = vi.mocked(tdApi.getTrades).mock.calls.length
    await wrapper.get('[data-test="stub-scroll-end"]').trigger('click')
    await flushPromises()
    expect(tdApi.getTrades).toHaveBeenCalledTimes(callsAfterSort)
    expect(tradeIds(wrapper)).toEqual(['t4', 't5'])
    wrapper.unmount()
  })

  it('加载更多 / 自动加载：排序激活时翻页带 cursor + sort + dir 并按服务端顺序追加；取消排序后翻页不带 sort/dir', async () => {
    vi.mocked(tdApi.getTrades)
      .mockResolvedValueOnce(listResponse(defaultRows([
        trade({ trade_id: 't2', price: 5 }),
        trade({ trade_id: 't1', price: 9 }),
      ], 10), { next_cursor: 'c1' }))
      .mockResolvedValueOnce(listResponse(sortedRows([
        trade({ trade_id: 't1', price: 1 }),
        trade({ trade_id: 't2', price: 2 }),
      ]), { next_cursor: 'c2' }))
      .mockResolvedValueOnce(listResponse(sortedRows([
        trade({ trade_id: 't3', price: 3 }),
        trade({ trade_id: 't4', price: 4 }),
      ]), { next_cursor: null }))
      .mockResolvedValueOnce(listResponse(sortedRows([
        trade({ trade_id: 't4', price: 4 }),
        trade({ trade_id: 't3', price: 3 }),
        trade({ trade_id: 't2', price: 2 }),
        trade({ trade_id: 't1', price: 1 }),
      ]), { next_cursor: 'd1' }))
      .mockResolvedValueOnce(listResponse(sortedRows([trade({ trade_id: 't5', price: 0 })]), { next_cursor: null }))
      .mockResolvedValueOnce(listResponse(defaultRows([
        trade({ trade_id: 't2' }),
        trade({ trade_id: 't1' }),
      ], 10), { next_cursor: 'n1' }))
      .mockResolvedValueOnce(listResponse(defaultRows([trade({ trade_id: 't9' })], 5), { next_cursor: null }))
    const wrapper = await mountTrades()
    expect(tdApi.getTrades).toHaveBeenCalledTimes(1)

    // 开启升序排序：重查首页
    await clickSort(wrapper, 'price')
    expect(tdApi.getTrades).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'price', dir: 'asc' })
    expect(tradeIds(wrapper)).toEqual(['t1', 't2'])

    // 自动加载下一页：带 cursor + sort + dir；追加服务端返回顺序、不重复不遗漏
    await wrapper.get('[data-test="stub-scroll-end"]').trigger('click')
    await flushPromises()
    expect(tdApi.getTrades).toHaveBeenLastCalledWith({
      ...BASE_QUERY,
      cursor: 'c2',
      sort: 'price',
      dir: 'asc',
    })
    expect(tradeIds(wrapper)).toEqual(['t1', 't2', 't3', 't4'])

    // 切到降序（新首页无 cursor），再翻页仍带 cursor + sort + dir
    await clickSort(wrapper, 'price')
    expect(tdApi.getTrades).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'price', dir: 'desc' })
    expect(lastTradeQuery()).not.toHaveProperty('cursor')
    expect(tradeIds(wrapper)).toEqual(['t4', 't3', 't2', 't1'])
    await wrapper.get('[data-test="stub-scroll-end"]').trigger('click')
    await flushPromises()
    expect(tdApi.getTrades).toHaveBeenLastCalledWith({
      ...BASE_QUERY,
      cursor: 'd1',
      sort: 'price',
      dir: 'desc',
    })
    expect(tradeIds(wrapper)).toEqual(['t4', 't3', 't2', 't1', 't5'])

    // 取消排序：默认首页请求无 sort / dir / cursor；之后翻页也不带 sort / dir
    await clickSort(wrapper, 'price')
    const cancelQuery = lastTradeQuery()
    expect(cancelQuery).toEqual(BASE_QUERY)
    expect('sort' in cancelQuery).toBe(false)
    expect('dir' in cancelQuery).toBe(false)
    expect(tradeIds(wrapper)).toEqual(['t2', 't1'])
    await wrapper.get('[data-test="stub-scroll-end"]').trigger('click')
    await flushPromises()
    const defaultPage2 = lastTradeQuery()
    expect(defaultPage2).toEqual({ ...BASE_QUERY, cursor: 'n1' })
    expect('sort' in defaultPage2).toBe(false)
    expect('dir' in defaultPage2).toBe(false)
    expect(tradeIds(wrapper)).toEqual(['t2', 't1', 't9'])
    wrapper.unmount()
  })

  it('持久化：登录用户按 dztrader:table-row-sort:v1:<user_id> 恢复排序 → 首个请求带 sort/dir 且不带 cursor；点击后写新状态', async () => {
    signInAs(7)
    localStorage.setItem(
      `${ROW_SORT_STORAGE_KEY}:7`,
      `{"${PAGE_ID}":{"key":"price","dir":"desc"}}`)
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse(sortedRows([
      trade({ trade_id: 't3', price: 1 }),
      trade({ trade_id: 't2', price: 5 }),
      trade({ trade_id: 't1', price: 9 }),
    ])))
    const wrapper = await mountTrades()
    expect(tdApi.getTrades).toHaveBeenCalledTimes(1)
    expect(tdApi.getTrades).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'price', dir: 'desc' })
    expect(lastTradeQuery()).not.toHaveProperty('cursor')
    expect(headerCellOf(wrapper, 'price').getAttribute('aria-sort')).toBe('descending')
    expect(indicatorOf(wrapper, 'price')).toBe('▼')
    expect(tradeIds(wrapper)).toEqual(['t3', 't2', 't1'])
    expect(localStorage.getItem(`${ROW_SORT_STORAGE_KEY}:7`)).toBe(
      `{"${PAGE_ID}":{"key":"price","dir":"desc"}}`)
    expect(localStorage.getItem(ROW_SORT_STORAGE_KEY)).toBeNull()
    // 排序不写列状态存储
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBeNull()
    expect(localStorage.getItem(`${TABLE_COLUMN_STATE_STORAGE_KEY}:7`)).toBeNull()

    // 点击同列：desc → 取消（无 sort/dir 请求；本机条目清除）
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse(defaultRows([
      trade({ trade_id: 't2' }),
      trade({ trade_id: 't1' }),
    ], 10)))
    await clickSort(wrapper, 'price')
    expect(tdApi.getTrades).toHaveBeenLastCalledWith(BASE_QUERY)
    expect(tradeIds(wrapper)).toEqual(['t2', 't1'])
    expect(localStorage.getItem(`${ROW_SORT_STORAGE_KEY}:7`)).toBeNull()

    // 再点击：升序 → 落盘 asc
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse(sortedRows([
      trade({ trade_id: 't1' }),
      trade({ trade_id: 't2' }),
    ])))
    await clickSort(wrapper, 'price')
    expect(tdApi.getTrades).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'price', dir: 'asc' })
    expect(localStorage.getItem(`${ROW_SORT_STORAGE_KEY}:7`)).toBe(
      `{"${PAGE_ID}":{"key":"price","dir":"asc"}}`)
    expect(localStorage.getItem(ROW_SORT_STORAGE_KEY)).toBeNull()
    wrapper.unmount()
  })

  it('持久化未知列 / 坏方向：回落无排序，首个请求不带 sort/dir', async () => {
    signInAs(7)
    localStorage.setItem(
      `${ROW_SORT_STORAGE_KEY}:7`,
      `{"${PAGE_ID}":{"key":"removedColumn","dir":"asc"}}`)
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([trade({ trade_id: 't1' })]))
    const first = await mountTrades()
    expect(tdApi.getTrades).toHaveBeenLastCalledWith(BASE_QUERY)
    const firstQuery = lastTradeQuery()
    expect('sort' in firstQuery).toBe(false)
    expect('dir' in firstQuery).toBe(false)
    expect(headerCellOf(first, 'price').getAttribute('aria-sort')).toBe('none')
    first.unmount()

    localStorage.setItem(
      `${ROW_SORT_STORAGE_KEY}:7`,
      `{"${PAGE_ID}":{"key":"price","dir":"up"}}`)
    vi.mocked(tdApi.getTrades).mockClear()
    const second = await mountTrades()
    expect(tdApi.getTrades).toHaveBeenCalledTimes(1)
    const secondQuery = lastTradeQuery()
    expect(secondQuery).toEqual(BASE_QUERY)
    expect('sort' in secondQuery).toBe(false)
    expect('dir' in secondQuery).toBe(false)
    second.unmount()
  })

  it('列 key → 服务端白名单字段映射：13 列全覆盖（账户名称 / 账户 ID 同映射 account_id）', async () => {
    expect(TRADE_SORT_FIELDS.map(([key]) => key)).toEqual([...TRADE_KEYS])
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([
      trade({ trade_id: 't1' }),
      trade({ trade_id: 't2' }),
    ]))
    const wrapper = await mountTrades()
    for (const [index, [key, field]] of TRADE_SORT_FIELDS.entries()) {
      await clickSort(wrapper, key)
      const query = vi.mocked(tdApi.getTrades).mock.calls[index + 1]![0] as unknown as Record<string, unknown>
      expect(query.sort, `${key} 列应映射到 ${field}`).toBe(field)
      expect(query.dir).toBe('asc')
      expect(query).not.toHaveProperty('cursor')
    }
    expect(tdApi.getTrades).toHaveBeenCalledTimes(TRADE_SORT_FIELDS.length + 1)
    wrapper.unmount()
  })

  it('排序只改行序：列顺序 / 显隐 / 列宽 / 列状态存储均不变；取消回默认请求（无 sort/dir）与默认响应顺序', async () => {
    const seedOrder = [
      'price', 'date', 'time', 'account', 'accountId', 'instrument', 'exchange', 'direction',
      'effect', 'volume', 'tradeId', 'orderId', 'strategy',
    ]
    const seedVisible = seedOrder.filter(key => key !== 'time')
    const rawBefore = JSON.stringify({
      [PAGE_ID]: {
        version: TABLE_COLUMN_STATE_VERSION,
        order: seedOrder,
        visible: seedVisible,
        widths: { date: 180, price: 90 },
      },
    })
    localStorage.setItem(TABLE_COLUMN_STATE_STORAGE_KEY, rawBefore)
    vi.mocked(tdApi.getTrades)
      .mockResolvedValueOnce(listResponse(defaultRows([
        trade({ trade_id: 't1', price: 9 }),
        trade({ trade_id: 't2', price: 5 }),
        trade({ trade_id: 't3', price: 1 }),
      ], 10)))
      .mockResolvedValueOnce(listResponse(sortedRows([
        trade({ trade_id: 't3', price: 1 }),
        trade({ trade_id: 't2', price: 5 }),
        trade({ trade_id: 't1', price: 9 }),
      ])))
      .mockResolvedValueOnce(listResponse(sortedRows([
        trade({ trade_id: 't1' }),
        trade({ trade_id: 't2' }),
        trade({ trade_id: 't3' }),
      ])))
      .mockResolvedValueOnce(listResponse(defaultRows([
        trade({ trade_id: 't2' }),
        trade({ trade_id: 't1' }),
        trade({ trade_id: 't3' }),
      ], 10)))
    const wrapper = await mountTrades()
    expect(tradeIds(wrapper)).toEqual(['t1', 't2', 't3'])
    expect(headerColumnKeys(wrapper)).toEqual(seedVisible)
    expect(headerCellOf(wrapper, 'date').style.width).toBe('180px')
    expect(headerCellOf(wrapper, 'price').style.width).toBe('90px')
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBe(rawBefore)

    // 按价格升序：只改行序；表头列顺序 / 显隐 / 每列宽度 / 列状态存储原样不动
    await clickSort(wrapper, 'price')
    expect(tradeIds(wrapper)).toEqual(['t3', 't2', 't1'])
    expect(headerColumnKeys(wrapper)).toEqual(seedVisible)
    expect(headerCellOf(wrapper, 'date').style.width).toBe('180px')
    expect(headerCellOf(wrapper, 'price').style.width).toBe('90px')
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBe(rawBefore)
    expect(Object.keys(JSON.parse(rawBefore)[PAGE_ID]).sort()).toEqual([
      'order', 'version', 'visible', 'widths',
    ])

    // 降序后再取消排序：回默认请求（无 sort/dir）与默认响应顺序，列状态仍不变
    await clickSort(wrapper, 'price')
    expect(tdApi.getTrades).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'price', dir: 'desc' })
    await clickSort(wrapper, 'price')
    expect(tdApi.getTrades).toHaveBeenLastCalledWith(BASE_QUERY)
    expect(tradeIds(wrapper)).toEqual(['t2', 't1', 't3'])
    expect(headerColumnKeys(wrapper)).toEqual(seedVisible)
    expect(headerCellOf(wrapper, 'date').style.width).toBe('180px')
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBe(rawBefore)
    wrapper.unmount()
  })

  it('preserveOrder 接线：排序激活保留服务端源顺序；取消排序后回 store 默认 sort_key 降序合并', async () => {
    vi.mocked(tdApi.getTrades)
      .mockResolvedValueOnce(listResponse(defaultRows([
        trade({ trade_id: 't1' }),
        trade({ trade_id: 't2' }),
      ], 10)))
      .mockResolvedValueOnce(listResponse(sortedRows([
        trade({ trade_id: 't2', price: 1 }),
        trade({ trade_id: 't1', price: 2 }),
      ])))
      .mockResolvedValueOnce(listResponse(sortedRows([
        trade({ trade_id: 't1', price: 2 }),
        trade({ trade_id: 't2', price: 1 }),
      ])))
      .mockResolvedValueOnce(listResponse([
        { ...trade({ trade_id: 't3' }), sort_key: 'b' },
        { ...trade({ trade_id: 't1' }), sort_key: 'a' },
        { ...trade({ trade_id: 't2' }), sort_key: 'c' },
      ]))
    const wrapper = await mountTrades()
    expect(tradeIds(wrapper)).toEqual(['t1', 't2'])

    // 升序激活：服务端返回 [t2, t1]，其 sort_key 故意逆序——preserveOrder=true 保留服务端顺序
    await clickSort(wrapper, 'price')
    expect(lastTradeQuery()).toMatchObject({ sort: 'price', dir: 'asc' })
    expect(tradeIds(wrapper)).toEqual(['t2', 't1'])
    await clickSort(wrapper, 'price')
    expect(tradeIds(wrapper)).toEqual(['t1', 't2'])

    // 取消排序：请求不带 sort/dir；preserveOrder=false → 回默认 sort_key 降序合并（c, b, a → t2, t3, t1）
    await clickSort(wrapper, 'price')
    expect(lastTradeQuery()).toEqual(BASE_QUERY)
    expect(tradeIds(wrapper)).toEqual(['t2', 't3', 't1'])
    wrapper.unmount()
  })
})
