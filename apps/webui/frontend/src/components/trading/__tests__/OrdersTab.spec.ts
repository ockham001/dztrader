import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { nextTick } from 'vue'
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import OrdersTab from '../OrdersTab.vue'
import {
  TD_BATCH_INTERVAL_MS,
  __resetTdBatchSchedulerForTests,
  useTdOrdersStore,
} from '@/stores/tdOrders'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { useAuthStore } from '@/stores/auth'
import { useToastStore } from '@/stores/toast'
import { installClipboardStub, restoreClipboard } from '@/test-utils/clipboard'
import { installDownloadStub, readCsvBlob } from './exportTestHelpers'
import type { DownloadStub } from './exportTestHelpers'
import { createMediaBlock, createStyleRuleBody } from './styleRuleBody'
import { COLUMN_WIDTHS_STORAGE_KEY } from '@/composables/dataBrowserColumnWidths'
import { tdApi } from '@/api/td'
import type { TdHistoryAccountEntry } from '@/api/td'
import type { TdOrderRow } from '@/types/api'

vi.mock('@/api/td', () => ({
  tdApi: { getOrders: vi.fn() },
}))

// 虚拟滚动容器：真实 RecycleScroller 依赖 DOM 尺寸/虚拟化计算，测试以「全量渲染 + 暴露
// scrollToItem」的 stub 替代（口径同 LogViewerTab.spec.ts）。items 数量仍可断言——
// 组件只把窗口行交给 RecycleScroller，DOM 行数与数据窗口一致。
const scrollToItem = vi.fn()
vi.mock('vue-virtual-scroller', () => ({
  RecycleScroller: {
    name: 'RecycleScroller',
    // Boolean 类型声明才能让 emit-update（无值属性）被 Vue 布尔转换，否则拿到空串 ''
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
        <div v-for="(item, index) in items" :key="item.order_id" class="stub-row" :data-order-id="item.order_id">
          <slot :item="item" :index="index" />
        </div>
      </div>`,
  },
}))

/** OrdersTab.vue 源码：scoped style 在 jsdom 里不注入，横向滚动 / grid 宽度只能做规则文本断言（同 DataView.spec.ts） */
const ordersTabSource = readFileSync(
  join(dirname(fileURLToPath(import.meta.url)), '..', 'OrdersTab.vue'),
  'utf8',
)

/** 取 OrdersTab.vue scoped style 里某选择器的规则体（选择器按整行字面量匹配，同 DataView.spec.ts） */
const styleRuleBody = createStyleRuleBody(ordersTabSource, 'OrdersTab.vue')

/** 取 OrdersTab.vue scoped style 里某条 `@media` 的整段规则体（响应式形态只能做规则文本断言） */
const mediaBlock = createMediaBlock(ordersTabSource, 'OrdersTab.vue')

/** 选中交易日（历史直查作用域） */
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

function row(overrides: Partial<TdOrderRow> = {}): TdOrderRow {
  const orderId = overrides.order_id ?? 1
  return {
    account_id: 'acc_a',
    date: '20261009',
    order_id: orderId,
    strategy_id: 'stg_demo',
    instrument_id: 'rb2601',
    exchange_id: 'SHFE',
    direction: 'Long',
    position_effect: 'Open',
    price_type: 'Limit',
    status: 'PartTraded',
    price: 3512.5,
    volume: 2,
    volume_traded: 1,
    remark: '',
    time: 32400,
    avg_price: 3512.3,
    price_decimals: 1,
    avg_price_decimals: 3,
    seq: orderId,
    sort_key: `k-${String(orderId).padStart(6, '0')}`,
    ...overrides,
  }
}

function listResponse(items: TdOrderRow[], overrides: Record<string, unknown> = {}) {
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

describe('OrdersTab 历史直查渲染与交互（#737，契约 rest §2.9）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    __resetTdBatchSchedulerForTests()
    vi.useFakeTimers()
    vi.resetAllMocks()
    scrollToItem.mockClear()
  })
  afterEach(() => {
    vi.useRealTimers()
    __resetTdBatchSchedulerForTests()
  })

  it('挂载时按历史作用域（date + 历史账户集）拉基线并渲染行', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([
      row({ order_id: 2, price: 3512.5, price_decimals: 1, avg_price: 3512.3, avg_price_decimals: 3 }),
      row({ order_id: 1, avg_price: null, volume_traded: 0, status: 'NotTraded' }),
    ]))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()

    // 历史直查：请求带 date（作用域），不带 accounts = 该交易日全部账户
    expect(tdApi.getOrders).toHaveBeenCalledWith({
      limit: 200,
      date: SELECTED_DAY,
      accounts: undefined,
    })
    expect(wrapper.findAll('.stub-row')).toHaveLength(2)
    const text = wrapper.text()
    // #793：顶部「交易日 xxx · 显示 N 条」文字行已移除（交易日由页面壳的日期选择器承担）
    expect(wrapper.find('.td-orders__meta').exists()).toBe(false)
    expect(text).not.toContain('交易日 2026-10-09')
    // #793 新列：日期（YYYYMMDD → YYYY-MM-DD）与交易所
    expect(wrapper.find('.stub-row .td-order__col--date').text()).toBe('2026-10-09')
    expect(wrapper.find('.stub-row .td-order__col--exchange').text()).toBe('SHFE')
    expect(text).toContain('09:00:00')
    // #848：账户拆两列——名称列在本用例没有配置展示名，回落 account_id（不留空单元格）；
    // ID 列展示行内 account_id 原值（可复制）
    expect(wrapper.find('.stub-row .td-order__col--account').text()).toBe('acc_a')
    expect(wrapper.find('.stub-row .td-order__col--account-id').text()).toBe('acc_a')
    expect(text).toContain('rb2601')
    expect(text).toContain('买')
    expect(text).toContain('开仓')
    expect(text).toContain('3512.5')
    expect(text).toContain('3512.300')
    expect(text).toContain('部分成交')
    // #792：方向色语义与仪表盘一致——Long（买）= trade-buy（涨色红），不染卖色
    const directionCells = wrapper.findAll('.stub-row .td-order__col--direction')
    expect(directionCells).toHaveLength(2)
    for (const cell of directionCells) {
      expect(cell.classes()).toContain('trade-buy')
      expect(cell.classes()).not.toContain('trade-sell')
    }
    wrapper.unmount()
  })

  it('方向色语义与仪表盘一致（#792）：买 = trade-buy、卖 = trade-sell、净/未知不染色', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([
      row({ order_id: 1, direction: 'Long' }),
      row({ order_id: 2, direction: 'Short' }),
      row({ order_id: 3, direction: 'Net' }),
      row({ order_id: 4, direction: 'Unknown' }),
    ]))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()

    /** 按方向文案取方向单元格（行序由 sort_key 决定，不依赖渲染顺序） */
    const cell = (text: string) =>
      wrapper.findAll('.stub-row .td-order__col--direction').find(node => node.text() === text)!

    const buy = cell('买')
    expect(buy.classes()).toContain('trade-buy')
    expect(buy.classes()).not.toContain('trade-sell')
    // 方向语义类仍在（列宽自 #793 起由行内 width 给出，不再由 CSS flex 类承担）
    expect(buy.classes()).toContain('td-order__col--direction')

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

  it('账户名称列显示 account_name、账户 ID 列显示 id 文本；筛选面板与请求参数仍用 id（ADR 0056/#470 AC3）', async () => {
    // 展示名来源之一 = 配置镜像（WS td_rtn_config）；组件按 id 现查
    useTdAccountsStore().applyTdConfig('dztd_ctp', {
      qry_min_interval_ms: 1100,
      accounts: [{ account_id: 'acc_a', account_name: '主账户', enabled: true, ext: { broker_id: '9999', password: '****' } }],
      ext: {},
    })
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 1 })]))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()

    const nameCell = wrapper.find('.stub-row .td-order__col--account')
    expect(nameCell.text()).toBe('主账户')
    // #848：账户 ID 从悬停 title 提升为独立列（可复制、窄屏收起）；过滤/请求参数始终是 id
    const idCell = wrapper.find('.stub-row .td-order__col--account-id')
    expect(idCell.text()).toBe('acc_a')
    // 窄屏隐藏标记只挂在 ID 列上（名称列任何宽度都保留）
    expect(idCell.classes()).toContain('td-list__col--narrow-hidden')
    expect(nameCell.classes()).not.toContain('td-list__col--narrow-hidden')

    await wrapper.find('[aria-controls="td-order-account-filter"]').trigger('click')
    const labels = wrapper.findAll('.td-orders__filter-label').map(node => node.text())
    expect(labels).toContain('主账户')
    // 无名账户回落 id
    expect(labels).toContain('acc_b')
    const boxes = wrapper.findAll('[data-test="td-account-filter"] input[type="checkbox"]')
    expect(boxes[0].attributes('aria-label')).toBe('筛选账户 主账户')
    expect(boxes[0].attributes('title')).toBe('acc_a')
    wrapper.unmount()
  })

  it('已删除账户：标灰 + 「已删除」徽标，且仍可筛选（历史数据必须可回看）', async () => {
    const wrapper = mount(OrdersTab, {
      props: props({
        accountOptions: ['acc_a', 'acc_gone'],
        accountMeta: [
          meta({ account_id: 'acc_a' }),
          meta({ account_id: 'acc_gone', account_name: '', deleted: true }),
        ],
      }),
    })
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 1 })]))
    await flushPromises()

    await wrapper.find('[aria-controls="td-order-account-filter"]').trigger('click')
    const labels = wrapper.findAll('.td-orders__filter-label')
    expect(labels).toHaveLength(2)

    // 已删除账户：文字 + 徽标 + 标灰样式；id 仍在 title
    const goneLabel = labels[1]
    expect(goneLabel.text()).toContain('acc_gone')
    expect(goneLabel.text()).toContain('已删除')
    expect(goneLabel.classes()).toContain('td-orders__filter-label--deleted')
    const badge = goneLabel.find('[data-test="td-account-deleted-badge"]')
    expect(badge.exists()).toBe(true)

    // 未删除账户不带徽标
    expect(labels[0].find('[data-test="td-account-deleted-badge"]').exists()).toBe(false)

    // 仍可勾选：取消 acc_a 后按已删除账户过滤重拉（历史行可查）
    const boxes = wrapper.findAll('[data-test="td-account-filter"] input[type="checkbox"]')
    expect((boxes[1].element as HTMLInputElement).disabled).toBe(false)
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 3, account_id: 'acc_gone' })]))
    await boxes[0].setValue(false)
    await flushPromises()

    expect(tdApi.getOrders).toHaveBeenLastCalledWith({
      limit: 200,
      date: SELECTED_DAY,
      accounts: ['acc_gone'],
    })
    expect(wrapper.find('.stub-row').exists()).toBe(true)
    wrapper.unmount()
  })

  it('PartTradedCancelled（部分成交后撤销，终态）用中性标签，不染成进行中的蓝', async () => {
    // #581 / 契约 rest §2.9.3：新终态必须有显式视觉分支——落进 default 虽然也是中性色，
    // 但一旦以后 default 改成别的色就会静默漂移，所以这里钉住「与 Cancelled 同族」。
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([
      row({ order_id: 1, status: 'PartTradedCancelled', volume: 3, volume_traded: 1 }),
    ]))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()

    const statusCell = wrapper.find('.stub-row .td-order__col--status')
    expect(statusCell.text()).toBe('部分成交后撤销')
    const tag = statusCell.find('.ds-tag')
    expect(tag.classes()).toContain('ds-tag')
    expect(tag.classes()).not.toContain('ds-tag--brand')   // 不是「进行中」色
    expect(tag.classes()).not.toContain('ds-tag--success') // 不是「已完成」色
    expect(tag.classes()).not.toContain('ds-tag--danger')  // 不是「废单」色
    wrapper.unmount()
  })

  it('avg_price 为 null（无成交）显示破折号，不显示 0', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([
      row({ order_id: 1, avg_price: null, volume_traded: 0, status: 'NotTraded' }),
    ]))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()

    const cells = wrapper.findAll('.stub-row .td-order__col').map(cell => cell.text())
    expect(cells).toContain('—')
    expect(cells).not.toContain('0.000')
    wrapper.unmount()
  })

  it('首屏加载中显示加载态，不抢先显示空态', async () => {
    let resolveRequest: (value: unknown) => void = () => {}
    vi.mocked(tdApi.getOrders).mockReturnValue(new Promise((resolve) => {
      resolveRequest = resolve as (value: unknown) => void
    }) as never)
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await nextTick()

    expect(wrapper.text()).toContain('加载中')
    expect(wrapper.find('[data-test="td-orders-empty"]').exists()).toBe(false)

    resolveRequest(listResponse([]))
    await flushPromises()
    expect(wrapper.find('[data-test="td-orders-empty"]').exists()).toBe(true)
    wrapper.unmount()
  })

  it('降级响应展示统一降级提示条（不白屏、不显示 0 冒充数据）', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue({ available: false, reason: 'not_found' })
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()

    const banner = wrapper.find('[data-test="td-degraded-banner"]')
    expect(banner.exists()).toBe(true)
    expect(banner.text()).toContain('交易数据')
    expect(wrapper.findAll('.stub-row')).toHaveLength(0)
    // 降级不是"无数据"空态：不显示承诺"无委托"的空态文案
    expect(wrapper.find('[data-test="td-orders-empty"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('行情库不可用（market_reason）→ 列表照常渲染 + 精度轻提示，不进降级态', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(
      listResponse([row({ order_id: 1 })], { market_reason: 'not_found' }),
    )
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()

    expect(wrapper.find('[data-test="td-degraded-banner"]').exists()).toBe(false)
    const hint = wrapper.find('[data-test="td-market-hint"]')
    expect(hint.exists()).toBe(true)
    expect(hint.text()).toContain('行情库尚未建立')
    expect(hint.text()).toContain('价格小数位')
    expect(hint.text()).toContain('偏差')
    expect(hint.text()).not.toContain('行情源')
    wrapper.unmount()
  })

  it('行情库可用（无 market_reason）→ 不出现轻提示', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 1 })]))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()
    expect(wrapper.find('[data-test="td-market-hint"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('无历史账户 → 「暂无历史账户」空态（不再有「无在线交易账户」历史页文案）', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(
      listResponse([], { trading_day: null, online_accounts: [] }))
    const wrapper = mount(OrdersTab, { props: props({ accountOptions: [], accountMeta: [] }) })
    await flushPromises()

    const empty = wrapper.find('[data-test="td-orders-empty"]')
    expect(empty.exists()).toBe(true)
    expect(empty.text()).toContain('暂无历史账户')
    expect(empty.text()).not.toContain('无在线交易账户')
    wrapper.unmount()
  })

  it('有历史账户但该日无行 → 「该交易日暂无委托」空态', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([]))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()

    const empty = wrapper.find('[data-test="td-orders-empty"]')
    expect(empty.text()).toContain('该交易日暂无委托')
    expect(empty.text()).not.toContain('无在线交易账户')
    wrapper.unmount()
  })

  it('账户筛选：默认全选（选项来自历史账户集），取消一个账户后按 accounts + date 重拉', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 1 })]))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()

    await wrapper.find('[aria-controls="td-order-account-filter"]').trigger('click')
    const boxes = wrapper.findAll('[data-test="td-account-filter"] input[type="checkbox"]')
    expect(boxes).toHaveLength(2)
    expect(boxes.every(box => (box.element as HTMLInputElement).checked)).toBe(true)

    vi.mocked(tdApi.getOrders).mockResolvedValueOnce(listResponse([row({ order_id: 2 })]))
    await boxes[1].trigger('change')
    await flushPromises()

    expect(tdApi.getOrders).toHaveBeenLastCalledWith({
      limit: 200,
      date: SELECTED_DAY,
      accounts: ['acc_a'],
    })
    // 计数文案：从「全部」变成 1/2
    expect(wrapper.text()).toContain('账户 1/2')
    wrapper.unmount()
  })

  it('不允许取消最后一个账户（空筛选在契约里等价于「全部」，会造成歧义）', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 1 })]))
    const wrapper = mount(OrdersTab, {
      props: props({ accountOptions: ['acc_a'], accountMeta: [meta()] }),
    })
    await flushPromises()
    await wrapper.find('[aria-controls="td-order-account-filter"]').trigger('click')

    const box = wrapper.find('[data-test="td-account-filter"] input[type="checkbox"]')
    expect((box.element as HTMLInputElement).disabled).toBe(true)
    await box.trigger('change')
    await flushPromises()

    expect(tdApi.getOrders).toHaveBeenCalledTimes(1)
    wrapper.unmount()
  })

  it('筛选面板「全选」恢复全选（请求不再带 accounts）', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 1 })]))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()
    await wrapper.find('[aria-controls="td-order-account-filter"]').trigger('click')
    const boxes = wrapper.findAll('[data-test="td-account-filter"] input[type="checkbox"]')
    vi.mocked(tdApi.getOrders).mockResolvedValueOnce(listResponse([row({ order_id: 2 })]))
    await boxes[1].trigger('change')
    await flushPromises()
    expect(tdApi.getOrders).toHaveBeenLastCalledWith({
      limit: 200,
      date: SELECTED_DAY,
      accounts: ['acc_a'],
    })

    vi.mocked(tdApi.getOrders).mockResolvedValueOnce(listResponse([row({ order_id: 3 })]))
    const selectAllBtn = wrapper.findAll('button').find(btn => btn.text() === '全选')
    expect(selectAllBtn).toBeTruthy()
    await selectAllBtn!.trigger('click')
    await flushPromises()

    expect(tdApi.getOrders).toHaveBeenLastCalledWith({
      limit: 200,
      date: SELECTED_DAY,
      accounts: undefined,
    })
    wrapper.unmount()
  })

  it('虚拟滚动开启 update 事件（RecycleScroller emitUpdate，否则预取永不触发）', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 1 })]))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()

    expect(wrapper.findComponent({ name: 'RecycleScroller' }).props('emitUpdate')).toBe(true)
    wrapper.unmount()
  })

  it('滚动接近底部时按游标预取下一页（作用域 date 不丢）', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValueOnce(
      listResponse([row({ order_id: 1, seq: 1 })], { next_cursor: 'c1' }))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()
    expect(tdApi.getOrders).toHaveBeenCalledTimes(1)

    vi.mocked(tdApi.getOrders).mockResolvedValueOnce(
      listResponse([row({ order_id: 0, seq: 0, sort_key: 'k-000000' })]))
    await wrapper.find('[data-test="stub-scroll-end"]').trigger('click')
    await flushPromises()

    expect(tdApi.getOrders).toHaveBeenLastCalledWith({
      limit: 200,
      cursor: 'c1',
      date: SELECTED_DAY,
      accounts: undefined,
    })
    expect(wrapper.findAll('.stub-row')).toHaveLength(2)
    wrapper.unmount()
  })

  it('切换交易日（props.date 变化）→ 新作用域丢游标从首页重拉', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValueOnce(
      listResponse([row({ order_id: 1 })], { next_cursor: 'c1' }))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()

    vi.mocked(tdApi.getOrders).mockResolvedValueOnce(
      listResponse([row({ order_id: 9, date: '20261008' })]))
    await wrapper.setProps({ date: '20261008' })
    await flushPromises()

    // 丢游标（不带 cursor）+ 新 date
    expect(tdApi.getOrders).toHaveBeenLastCalledWith({
      limit: 200,
      date: '20261008',
      accounts: undefined,
    })
    // #793：交易日文字行已移除，新作用域的日期改由首列（日期列）呈现
    expect(wrapper.find('.td-orders__meta').exists()).toBe(false)
    expect(wrapper.text()).not.toContain('交易日 2026-10-08')
    expect(wrapper.find('.stub-row .td-order__col--date').text()).toBe('2026-10-08')
    wrapper.unmount()
  })

  it('历史视图不提供撤单/批量撤单入口（ADR 0079 决策 4：不接 WS → 只能等超时的撤单不得提供）', async () => {
    // 契约依据：撤单确认信号只能来自 WS `td_order_report`（契约 webui-ws §5 第 18 条），
    // 而本页是纯 REST 历史视图（不接 WS）——在这里提供撤单会让用户面对永远不更新的台账。
    // 以 admin 身份挂载：若有人把「仅 admin」的撤单入口加回来，下面的不存在断言会红。
    localStorage.setItem('user_info', JSON.stringify({ role: 'admin', username: 'admin' }))
    useAuthStore().restoreUser()
    try {
      vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 42 })]))
      const wrapper = mount(OrdersTab, { props: LIST_PROPS })
      await flushPromises()

      // 无「操作」列、无行内撤单按钮、无批量撤单按钮
      expect(wrapper.text()).not.toContain('操作')
      expect(wrapper.find('[data-test="order-cancel-entry"]').exists()).toBe(false)
      expect(wrapper.find('[data-test="td-batch-cancel"]').exists()).toBe(false)

      // 行只读：不可聚焦、无「双击/Enter 撤单」语义
      const rowEl = wrapper.find('.td-order')
      expect(rowEl.attributes('tabindex')).toBeUndefined()
      expect(rowEl.attributes('title')).toBeUndefined()
      await rowEl.trigger('dblclick')
      await nextTick()
      expect(wrapper.find('[role="dialog"]').exists()).toBe(false)
      wrapper.unmount()
    } finally {
      localStorage.removeItem('user_info')
    }
  })

  // ===== WS 隔离（#737 AC：委托/成交 tab 不再注册/消费 WS）=====
  // 本仓**没有页面级 registerHandler 入口**：WS 注册集中在 main.ts import 的模块级
  // `composables/wsHandlers.ts`（全局、喂仪表盘实时 store）。所以「不注册」无法用
  // `registered.has(...)` 直接断言（那两个 type 为仪表盘注册着，恒真恒假都没意义）；
  // 替代判据 = 本组件不实例化实时 store + 历史实例无 eventType（store 层 no-op 用例见
  // tdListStore.spec）+ 下面的端到端隔离：实时事件改变实时 store，但本列表行与请求数不变。

  it('实时 store 收到 td_order_report 不影响历史列表、也不触发重拉（两套实例隔离）', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 1 })]))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()

    // 模拟 wsHandlers 把实时事件投给实时 store（与仪表盘同一条链路）
    const realtime = useTdOrdersStore()
    realtime.applyOrderEvent(row({ order_id: 2, seq: 2 }))
    await vi.advanceTimersByTimeAsync(TD_BATCH_INTERVAL_MS)
    await nextTick()

    // 实时 store（仪表盘口径）收到；历史 tab 的列表与请求都没变
    expect(realtime.rows).toHaveLength(1)
    expect(tdApi.getOrders).toHaveBeenCalledTimes(1)
    expect(wrapper.findAll('.stub-row')).toHaveLength(1)
    expect(wrapper.find('[data-test="td-new-rows-bubble"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('卸载时清理 store 定时器（离开页面后不再请求）', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue({ available: false, reason: 'busy' })
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()
    expect(tdApi.getOrders).toHaveBeenCalledTimes(1)

    wrapper.unmount()
    await vi.advanceTimersByTimeAsync(60_000)

    expect(tdApi.getOrders).toHaveBeenCalledTimes(1)
  })

  // ===== 导出 / 复制（#740：导出全部筛选结果 CSV + 复制选中行 TSV）=====

  describe('导出与复制（#740）', () => {

    let download: DownloadStub | null = null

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
    })

    it('导出 CSV：按游标拉全量（limit=1000，不是只导已加载页），文件名/中文表头/CRLF 齐备', async () => {
      // FileReader 在假定时器下不可靠：本用例用真实定时器
      vi.useRealTimers()
      const download = stubDownload()
      // 账户起名后，导出里「账户名称」= 展示名、「账户 ID」= 行内 id（两列不是同一个值）
      useTdAccountsStore().applyTdConfig('dztd_ctp', {
        qry_min_interval_ms: 1100,
        accounts: [{ account_id: 'acc_a', account_name: '主账户', enabled: true, ext: { broker_id: '9999', password: '****' } }],
        ext: {},
      })
      vi.mocked(tdApi.getOrders).mockImplementation(async (query = {}) => {
        if (query.limit !== 1000) return listResponse([row({ order_id: 1 })])
        if (query.cursor === undefined) {
          return listResponse([row({ order_id: 1 }), row({ order_id: 2 })], { next_cursor: 'c1' })
        }
        return listResponse([row({ order_id: 3 })])
      })
      const wrapper = mount(OrdersTab, { props: LIST_PROPS })
      await flushPromises()
      await wrapper.find('[data-test="td-export-start"]').trigger('click')
      await flushPromises()

      const exportQueries = vi.mocked(tdApi.getOrders).mock.calls
        .map(call => call[0])
        .filter(query => query?.limit === 1000)
      expect(exportQueries).toEqual([
        { limit: 1000, date: SELECTED_DAY, accounts: undefined },
        { limit: 1000, cursor: 'c1', date: SELECTED_DAY, accounts: undefined },
      ])
      expect(download.blobs).toHaveLength(1)
      expect(download.filename()).toMatch(/^委托-20261009-\d{8}-\d{6}\.csv$/)
      const csv = await readCsvBlob(download.blobs[0]!)
      // 列 = 页面可见列（#793：日期 / 交易所首列在前），表头 = 页面中文标签；3 行数据（跨两页）
      expect(csv).toContain('日期,时间,账户名称,账户 ID,合约,交易所,方向,开平,价格,数量,已成交,成交均价,状态,委托号,策略')
      // #848：两列相邻且名称在前（导出顺序 = 表格列顺序）
      expect(csv).toContain('账户名称,账户 ID')
      // #848：两列的**单元格值**分别取展示名与行内 account_id（ID 列不得是名称/空字段）
      expect(csv).toContain('主账户,acc_a')
      // #793：导出列由表格列数组派生——CSV 表头必须逐列等于页面表头标签。列数组里任一列缺
      // export 取值函数会在 setup 期抛错（挂载即失败），这条断言再钉住「列数组 = 导出列」同一性。
      const domLabels = wrapper.findAll('.td-orders__header .td-order__col--head')
        .map(cell => cell.text())
      expect(csv.replace(/^\uFEFF/, '').split('\r\n')[0]!.split(',')).toEqual(domLabels)
      expect(csv.split('\r\n').filter(Boolean)).toHaveLength(4)
      expect(csv).toContain('rb2601')
      // 完成后回到 idle：进度提示消失、提示成功
      expect(wrapper.find('[data-test="td-export-progress"]').exists()).toBe(false)
      expect(wrapper.get('[data-test="td-export-result"]').text()).toBe('已导出 3 行')
    })

    it('导出范围跟随当前账户筛选（accounts 参数 = 生效筛选，不是全部）', async () => {
      vi.useRealTimers()
      stubDownload()
      vi.mocked(tdApi.getOrders).mockImplementation(async (query = {}) => {
        if (query.limit === 1000) return listResponse([row({ order_id: 1 })])
        return listResponse([row({ order_id: 1, account_id: 'acc_a' })])
      })
      const wrapper = mount(OrdersTab, { props: LIST_PROPS })
      await flushPromises()
      // 取消勾选 acc_a → 生效筛选只剩 acc_b
      await wrapper.find('[aria-controls="td-order-account-filter"]').trigger('click')
      const boxes = wrapper.findAll('[data-test="td-account-filter"] input[type="checkbox"]')
      await boxes[0]!.trigger('change')
      await flushPromises()

      await wrapper.find('[data-test="td-export-start"]').trigger('click')
      await flushPromises()
      expect(vi.mocked(tdApi.getOrders)).toHaveBeenLastCalledWith({
        limit: 1000,
        date: SELECTED_DAY,
        accounts: ['acc_b'],
      })
    })

    it('导出一页后显示「已拉 N 行」进度，取消则不生成文件（且不报成功）', async () => {
      stubDownload()
      let resolveSecond: ((value: Awaited<ReturnType<typeof tdApi.getOrders>>) => void) | null = null
      vi.mocked(tdApi.getOrders).mockImplementation(async (query = {}) => {
        if (query.limit !== 1000) return listResponse([row({ order_id: 1 })])
        if (query.cursor === undefined) {
          return listResponse([row({ order_id: 1 })], { next_cursor: 'c1' })
        }
        return new Promise(resolve => { resolveSecond = resolve })
      })
      const wrapper = mount(OrdersTab, { props: LIST_PROPS })
      await flushPromises()
      await wrapper.find('[data-test="td-export-start"]').trigger('click')
      await flushPromises()

      const progress = wrapper.get('[data-test="td-export-progress"]')
      expect(progress.text()).toContain('已拉 1 行')
      expect(wrapper.find('[data-test="td-export-start"]').exists()).toBe(false)

      await wrapper.find('[data-test="td-export-cancel"]').trigger('click')
      resolveSecond!(listResponse([row({ order_id: 2 })]))
      await flushPromises()

      expect(wrapper.find('[data-test="td-export-progress"]').exists()).toBe(false)
      expect(wrapper.find('[data-test="td-export-error"]').exists()).toBe(false)
      expect(wrapper.get('[data-test="td-export-result"]').text())
        .toBe('已取消导出（已拉 2 行，未生成文件）')
    })

    it('导出失败可见且文案不说成成功（降级与网络失败两条路径）', async () => {
      vi.mocked(tdApi.getOrders).mockImplementation(async (query = {}) => {
        if (query.limit === 1000) return { available: false, reason: 'busy' }
        return listResponse([row({ order_id: 1 })])
      })
      const wrapper = mount(OrdersTab, { props: LIST_PROPS })
      await flushPromises()
      await wrapper.find('[data-test="td-export-start"]').trigger('click')
      await flushPromises()

      const error = wrapper.get('[data-test="td-export-error"]')
      expect(error.text()).toBe('导出失败：交易库繁忙')
      expect(error.attributes('role')).toBe('alert')
      let messages = useToastStore().items.map(item => item.message)
      expect(messages).toContain('导出失败：交易库繁忙')
      // 失败态覆盖成功态：结果节点不渲染（成功不再走 toast，ADR 0080 决策 4）
      expect(wrapper.find('[data-test="td-export-result"]').exists()).toBe(false)

      // 网络失败同样可见；错误文案不被上一条覆盖成「成功」
      vi.mocked(tdApi.getOrders).mockImplementation(async (query = {}) => {
        if (query.limit === 1000) throw new Error('网络错误')
        return listResponse([row({ order_id: 1 })])
      })
      await wrapper.find('[data-test="td-export-start"]').trigger('click')
      await flushPromises()
      expect(wrapper.get('[data-test="td-export-error"]').text()).toBe('导出失败：网络错误')
      messages = useToastStore().items.map(item => item.message)
      expect(messages).toContain('导出失败：网络错误')
      expect(wrapper.find('[data-test="td-export-result"]').exists()).toBe(false)
    })

    it('复制选中行：无选中禁用；选中后输出带中文表头的 TSV 并提示成功', async () => {
      const writeText = vi.fn(async (_text: string) => true)
      installClipboardStub({ writeText })
      vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([
        row({ order_id: 1 }),
        row({ order_id: 2 }),
      ]))
      const wrapper = mount(OrdersTab, { props: LIST_PROPS })
      await flushPromises()

      const copyButton = () => wrapper.get('[data-test="td-copy-selected"]')
      expect(copyButton().attributes('disabled')).toBeDefined()
      const boxes = wrapper.findAll('[data-test="td-order-select"]')
      expect(boxes).toHaveLength(2)

      await boxes[0]!.trigger('change')
      expect(copyButton().attributes('disabled')).toBeUndefined()
      expect(copyButton().text()).toContain('1')
      await copyButton().trigger('click')
      await flushPromises()

      expect(writeText).toHaveBeenCalledTimes(1)
      const text = writeText.mock.calls[0]![0] as string
      expect(text.split('\r\n')[0]).toBe('日期\t时间\t账户名称\t账户 ID\t合约\t交易所\t方向\t开平\t价格\t数量\t已成交\t成交均价\t状态\t委托号\t策略')
      expect(text.split('\r\n')[1]).toContain('rb2601')
      expect(text.split('\r\n')).toHaveLength(2)
      expect(wrapper.get('[data-test="td-export-result"]').text()).toBe('已复制 1 行')
    })

    it('表头复选框全选已加载行 / 再点取消全选', async () => {
      vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([
        row({ order_id: 1 }),
        row({ order_id: 2 }),
      ]))
      const wrapper = mount(OrdersTab, { props: LIST_PROPS })
      await flushPromises()
      const selectAll = () => wrapper.get('[data-test="td-orders-select-all"]')
      const checkedCount = () => wrapper
        .findAll('[data-test="td-order-select"]')
        .filter(box => (box.element as HTMLInputElement).checked).length

      await selectAll().trigger('change')
      expect(checkedCount()).toBe(2)
      expect(wrapper.get('[data-test="td-copy-selected"]').text()).toContain('2')
      await selectAll().trigger('change')
      expect(checkedCount()).toBe(0)
      expect(wrapper.get('[data-test="td-copy-selected"]').attributes('disabled')).toBeDefined()
    })
  })
})

// ===== #793：表格可横滚 + 每列显式 px 宽度 + 拖拽 / 键盘改宽持久化 =====
describe('OrdersTab（#793 列宽与横向滚动）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    __resetTdBatchSchedulerForTests()
    vi.useFakeTimers()
    vi.resetAllMocks()
    localStorage.clear()
  })
  afterEach(() => {
    vi.useRealTimers()
    __resetTdBatchSchedulerForTests()
    localStorage.clear()
  })

  /** 挂载并等首屏两行数据就绪 */
  async function mountLoaded() {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([
      row({ order_id: 1 }),
      row({ order_id: 2 }),
    ]))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()
    return wrapper
  }

  /** 日期列表头当前宽度（px）：拖拽 / 键盘改宽的唯一观测量 */
  function dateHeaderWidth(root: Element): number {
    const cell = root.querySelector('.td-orders__header .td-order__col--date') as HTMLElement | null
    expect(cell, '缺少日期列表头').not.toBeNull()
    return Number.parseFloat(cell!.style.width)
  }

  it('表头与数据行在同一个横向滚动容器内，x 轴由容器承担', async () => {
    const wrapper = await mountLoaded()

    const scroll = wrapper.find('[data-test="td-orders-grid-scroll"]')
    expect(scroll.exists()).toBe(true)
    const header = wrapper.find('.td-orders__header')
    const firstRow = wrapper.find('.stub-row')
    expect(header.exists()).toBe(true)
    expect(firstRow.exists()).toBe(true)
    // 表头与数据行同属一个滚动上下文（不是两个各自横滚的兄弟区）
    expect(scroll.element.contains(header.element)).toBe(true)
    expect(scroll.element.contains(firstRow.element)).toBe(true)
    expect(wrapper.findAll('[data-test="td-orders-grid-scroll"]')).toHaveLength(1)

    // jsdom 不注入 scoped 样式：横滚容器与内容宽度只做规则文本断言（同 DataView.spec.ts）
    const scrollRule = styleRuleBody('.td-orders__scroll')
    expect(scrollRule).toContain('overflow-x: auto')
    expect(scrollRule).toContain('overflow-y: hidden')
    const gridRule = styleRuleBody('.td-orders__grid')
    expect(gridRule).toContain('width: max-content')
    expect(gridRule).toContain('min-width: 100%')
    wrapper.unmount()
  })

  it('每列有显式 px 宽度（表头与数据行逐列同宽）', async () => {
    const wrapper = await mountLoaded()

    const headers = wrapper.findAll('.td-orders__header .td-order__col--head')
    const rowCells = wrapper
      .find('.stub-row')
      .findAll('.td-order__col')
      .filter(cell => !cell.classes().includes('td-order__col--select'))
    // COLUMNS 全量 15 列（#848 账户拆两列；行选择列没有列宽，不计入）
    expect(headers).toHaveLength(15)
    expect(rowCells).toHaveLength(15)

    const widths = (cells: { element: Element }[]): string[] =>
      cells.map(cell => (cell.element as HTMLElement).style.width)
    for (const width of [...widths(headers), ...widths(rowCells)]) {
      expect(width).toMatch(/^\d+px$/)
    }
    // 表头与数据行共用同一份 widthOf：逐列宽度必须相等，否则列错位
    expect(widths(rowCells)).toEqual(widths(headers))
    wrapper.unmount()
  })

  it('窄屏（<768）只隐藏账户 ID 列、保留账户名称列；隐藏只加渲染类，导出列不受影响', async () => {
    const wrapper = await mountLoaded()

    const headerName = wrapper.find('.td-orders__header .td-order__col--account')
    const headerId = wrapper.find('.td-orders__header .td-order__col--account-id')
    const rowName = wrapper.find('.stub-row .td-order__col--account')
    const rowId = wrapper.find('.stub-row .td-order__col--account-id')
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
    const allHeaderLabels = wrapper.findAll('.td-orders__header .td-order__col--head')
      .map(cell => cell.text())
    expect(allHeaderLabels).toContain('账户名称')
    expect(allHeaderLabels).toContain('账户 ID')
    wrapper.unmount()
  })

  it('拖拽表头右边界改宽：松手后按「页面标识 + 列 key」写入 localStorage，重挂载后保持', async () => {
    const wrapper = await mountLoaded()
    const startWidth = dateHeaderWidth(wrapper.element)
    const resizer = wrapper.find('[data-test="td-orders-resize-date"]')
    expect(resizer.exists()).toBe(true)

    // 按下手柄（真实 MouseEvent：handler 读 clientX / button）
    resizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 160 }))
    await nextTick()
    expect(dateHeaderWidth(wrapper.element)).toBe(startWidth + 60)
    // 拖动中不写存储（mouseup 才落盘）
    expect(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY)).toBeNull()

    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(JSON.parse(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY) ?? '{}')).toEqual({
      'trading-data:orders': { date: startWidth + 60 },
    })
    wrapper.unmount()

    // 重挂载（= 刷新页面）：列宽来自持久化覆盖
    const refreshed = await mountLoaded()
    expect(dateHeaderWidth(refreshed.element)).toBe(startWidth + 60)

    // 键盘 ArrowRight 微调 +16px 并立即持久化（拖拽的无障碍等价入口）
    await refreshed.find('[data-test="td-orders-resize-date"]').trigger('keydown', { key: 'ArrowRight' })
    await nextTick()
    expect(dateHeaderWidth(refreshed.element)).toBe(startWidth + 76)
    expect(JSON.parse(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY) ?? '{}')).toEqual({
      'trading-data:orders': { date: startWidth + 76 },
    })
    refreshed.unmount()
  })
})
