import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { nextTick } from 'vue'
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import { DOMWrapper, mount, flushPromises } from '@vue/test-utils'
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
import type { TdOrderRow, User } from '@/types/api'

vi.mock('@/api/td', () => ({
  tdApi: { getOrders: vi.fn() },
}))

// #859：列偏好跨设备同步的远端端点。默认无登录用户 → 适配器不订阅、不发请求；
// 只有下面的「登录用户」用例显式设置 auth.user 并预置远端投影。
vi.mock('@/api/preferences', () => ({
  userPreferencesApi: { get: vi.fn(), put: vi.fn() },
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

/** 挂载并等首屏两行数据就绪（列宽 / 列定制两个 describe 共用） */
async function mountLoaded(): Promise<ReturnType<typeof mount>> {
  vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([
    row({ order_id: 1 }),
    row({ order_id: 2 }),
  ]))
  const wrapper = mount(OrdersTab, { props: LIST_PROPS })
  await flushPromises()
  return wrapper
}

/** 日期列表头当前宽度（px）：拖拽 / 键盘改宽 / 重置列宽的唯一观测量 */
function dateHeaderWidth(root: Element): number {
  const cell = root.querySelector('.td-orders__header .td-order__col--date') as HTMLElement | null
  expect(cell, '缺少日期列表头').not.toBeNull()
  return Number.parseFloat(cell!.style.width)
}

/** 表头当前的生效顺序（用列宽手柄的 data-test 读出列 key，与面板行顺序可比） */
function headerColumnKeys(wrapper: ReturnType<typeof mount>): string[] {
  return wrapper.findAll('.td-orders__header [data-test^="td-orders-resize-"]')
    .map(handle => (handle.attributes('data-test') ?? '').replace('td-orders-resize-', ''))
}

/** 面板行当前的顺序（含隐藏列） */
function dialogColumnKeys(): string[] {
  return bodyDom().findAll('[data-test^="td-column-row-"]')
    .map(rowEl => (rowEl.attributes('data-test') ?? '').replace('td-column-row-', ''))
}

/** Modal 已 Teleport 到 body（#1119）：对话框内元素不在 wrapper 内，统一从 document.body 查 */
const bodyDom = () => new DOMWrapper(document.body)

// 用例结束确认 Teleport 到 body 的弹窗无残留并兜底清理，避免跨用例 DOM 泄漏（#1119）
afterEach(() => {
  const leaked = document.body.querySelector('[role="dialog"]')
  document.body.querySelectorAll('.modal-overlay').forEach((el) => el.remove())
  expect(leaked, '用例结束时 body 留有残留对话框').toBeNull()
})

describe('OrdersTab 历史直查渲染与交互（#737，契约 rest §2.9）', () => {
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
    // #848：账户 ID 从悬停 title 提升为独立列（可复制）；#1233 起任何宽度都默认渲染；过滤/请求参数始终是 id
    const idCell = wrapper.find('.stub-row .td-order__col--account-id')
    expect(idCell.text()).toBe('acc_a')
    // 两列相邻且名称在前（生效顺序由列状态对象给出，数据行靠 flex order 对齐表头）
    expect((idCell.element as HTMLElement).style.display).not.toBe('none')
    expect((nameCell.element as HTMLElement).style.display).not.toBe('none')
    expect(Number((idCell.element as HTMLElement).style.order))
      .toBe(Number((nameCell.element as HTMLElement).style.order) + 1)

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

  it('窄屏（<768）仍渲染账户 ID 列，且仍可在表格内点账户名称查看该行账户 ID（#889 / #1233，端到端）', async () => {
    // 名称与 ID 必须取不同值：证明入口取的是展示名、弹窗 ID 取的是行内 account_id（不是同一个值）
    useTdAccountsStore().applyTdConfig('dztd_ctp', {
      qry_min_interval_ms: 1100,
      accounts: [{ account_id: 'acc_a', account_name: '主账户', enabled: true, ext: { broker_id: '9999', password: '****' } }],
      ext: {},
    })
    installViewport(500)
    const wrapper = await mountLoaded()

    // #1233：账户 ID 列不再声明 hiddenBelow——窄屏同样渲染表头与数据行
    expect(wrapper.find('.td-orders__header .td-order__col--account-id').exists()).toBe(true)
    const idCell = wrapper.find('.stub-row .td-order__col--account-id').element as HTMLElement
    expect(idCell.textContent).toBe('acc_a')
    expect(idCell.style.display).not.toBe('none')

    // 账户名称单元格 = 共享详情入口（原生按钮，读屏名称含「账户 ID」）
    const nameCell = wrapper.get('.stub-row .td-order__col--account')
    expect(nameCell.element.tagName).toBe('BUTTON')
    expect(nameCell.text()).toBe('主账户')
    expect(nameCell.attributes('aria-label')).toBe('查看账户 主账户 的账户 ID')

    // 点击 → 同一个详情弹窗展示名称 + 行内 account_id；不导出、不离开表格
    expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)
    await nameCell.trigger('click')
    expect(bodyDom().get('.ds-dialog__title').text()).toBe('账户详情')
    expect(bodyDom().get('[data-test="td-account-detail-name"]').text()).toBe('主账户')
    expect(bodyDom().get('[data-test="td-account-detail-id"]').text()).toBe('acc_a')

    // 关闭后回到表格（弹窗由本 tab 持有，虚拟滚动行内不放模态）
    await bodyDom().get('.ds-dialog__close').trigger('click')
    expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)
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
      expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)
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
      // 列 = 当前生效顺序的全部列（#793 日期 / 交易所列在前；#854 起隐藏列也在导出里），
      // 表头 = 页面中文标签；3 行数据（跨两页）
      expect(csv).toContain('日期,时间,账户名称,账户 ID,合约,交易所,方向,开平,价格,数量,已成交,成交均价,状态,委托号,策略ID')
      // #848：两列相邻且名称在前（导出顺序 = 表格列顺序）
      expect(csv).toContain('账户名称,账户 ID')
      // #848：两列的**单元格值**分别取展示名与行内 account_id（ID 列不得是名称/空字段）
      expect(csv).toContain('主账户,acc_a')
      // #793：导出列由表格列数组派生——CSV 表头必须逐列等于页面表头标签（默认态无隐藏列，
      // 两边相等；隐藏 + 重排后的全列顺序由 #854 的用例单独钉住）。列数组里任一列缺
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
      expect(text.split('\r\n')[0]).toBe('日期\t时间\t账户名称\t账户 ID\t合约\t交易所\t方向\t开平\t价格\t数量\t已成交\t成交均价\t状态\t委托号\t策略ID')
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
    installViewport(1024)
  })
  afterEach(() => {
    vi.useRealTimers()
    __resetTdBatchSchedulerForTests()
    localStorage.clear()
    vi.unstubAllGlobals()
  })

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

  it('每列有显式 px 宽度与 flex order（表头与数据行逐列同宽、同序）', async () => {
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

    // #854：顺序也是显式的——数据行是逐列硬编码，重排靠 flex order；表头与数据行同一份
    // visibleOrder，因此两边的 order 序列必须逐列相等（否则拖上移会错位）
    const orders = (cells: { element: Element }[]): string[] =>
      cells.map(cell => (cell.element as HTMLElement).style.order)
    expect(orders(headers)).toEqual(orders(rowCells))
    expect(orders(headers)).toEqual(
      Array.from({ length: 15 }, (_, index) => String(index + 1)),
    )
    wrapper.unmount()
  })

  it('窄屏（<768）与宽屏一致渲染账户 ID 列（不再声明 hiddenBelow）；导出恒全列（见导出用例）', async () => {
    // 宽屏（1024）
    const wide = await mountLoaded()
    expect(wide.find('.td-orders__header .td-order__col--account-id').exists()).toBe(true)
    const wideCell = wide.find('.stub-row .td-order__col--account-id').element as HTMLElement
    expect(wideCell.style.display).not.toBe('none')
    const wideKeys = headerColumnKeys(wide)
    expect(wideKeys).toHaveLength(15)
    wide.unmount()

    // 窄屏（500）：#1233 起五表账户 ID 列不再声明 hiddenBelow，任何宽度都渲染账户名称 + 账户 ID 两列，
    // 表头列数 / 顺序与宽屏一致
    installViewport(500)
    const narrow = await mountLoaded()
    expect(narrow.find('.td-orders__header .td-order__col--account-id').exists()).toBe(true)
    expect(narrow.find('.td-orders__header .td-order__col--account').exists()).toBe(true)
    const idCell = narrow.find('.stub-row .td-order__col--account-id').element as HTMLElement
    expect(idCell.textContent).toBe('acc_a')
    expect(idCell.style.display).not.toBe('none')
    const nameCell = narrow.find('.stub-row .td-order__col--account').element as HTMLElement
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
    const resizer = wrapper.find('[data-test="td-orders-resize-date"]')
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
    // #854：列宽并入列状态对象（与顺序 / 显隐同一份、同一版本号），不再写旧列宽键
    expect(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY)).toBeNull()
    const saved = JSON.parse(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}')
    expect(saved['trading-data:orders']).toMatchObject({
      version: TABLE_COLUMN_STATE_VERSION,
      widths: { date: startWidth + 60 },
    })
    expect(saved['trading-data:orders'].order).toHaveLength(15)
    expect(saved['trading-data:orders'].visible).toHaveLength(15)
    wrapper.unmount()

    // 重挂载（= 刷新页面）：列宽来自持久化覆盖
    const refreshed = await mountLoaded()
    expect(dateHeaderWidth(refreshed.element)).toBe(startWidth + 60)

    // 键盘 ArrowRight 微调 +16px 并立即持久化（拖拽的无障碍等价入口）
    await refreshed.find('[data-test="td-orders-resize-date"]').trigger('keydown', { key: 'ArrowRight' })
    await nextTick()
    expect(dateHeaderWidth(refreshed.element)).toBe(startWidth + 76)
    expect(JSON.parse(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}')).toMatchObject({
      'trading-data:orders': { widths: { date: startWidth + 76 } },
    })
    refreshed.unmount()
  })

  it('旧列宽键不再参与列状态（#858 收口：迁移代码随旧实现退役，只剩一套持久化）', async () => {
    // 旧键（#793）里残留的条目不得改变新表的任何行为：宽度 / 顺序 / 显隐全部来自新状态对象
    localStorage.setItem(COLUMN_WIDTHS_STORAGE_KEY, JSON.stringify({
      'trading-data:orders': { date: 240 },
      instruments: { id: 150 },
    }))
    const wrapper = await mountLoaded()
    // 比原来的迁移用例更强：不只是「没读」，而是「读都没读」——旧键条目的宽度不生效
    expect(dateHeaderWidth(wrapper.element)).not.toBe(240)
    expect(dateHeaderWidth(wrapper.element)).toBeGreaterThan(0)
    // 新键此刻没有任何该页面的状态（否则说明另有写入路径）
    expect(JSON.parse(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}'))
      .not.toHaveProperty('trading-data:orders')
    wrapper.unmount()
  })
})

// ===== #1176：共享列宽引擎（按已加载行内容测宽 / 64–640 / 截断 title / 双击重置 / 选择列固定 24px）=====
describe('OrdersTab（#1176 共享列宽引擎）', () => {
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
    localStorage.clear()
    vi.unstubAllGlobals()
  })

  /** 挂载并返回指定的已加载行（默认两行 helper 的 strategy 太短，长值列宽用例要自备行） */
  async function mountRows(items: TdOrderRow[]): Promise<ReturnType<typeof mount>> {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse(items))
    const wrapper = mount(OrdersTab, { props: props() })
    await flushPromises()
    return wrapper
  }

  /** 表头某列的行内 width（px） */
  function headerWidthOf(wrapper: ReturnType<typeof mount>, selector: string): string {
    return (wrapper.find(`.td-orders__header ${selector}`).element as HTMLElement).style.width
  }

  /** 首条已加载行某数据单元格 */
  function rowCell(wrapper: ReturnType<typeof mount>, selector: string): HTMLElement {
    return wrapper.find(`.stub-row ${selector}`).element as HTMLElement
  }

  function storedOrdersState(): Record<string, unknown> {
    return JSON.parse(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}')['trading-data:orders']
  }

  it('内容自适应默认宽：表头与数据行按已加载行最宽值测宽（40 字符 → 344px），超 640 夹到 640px', async () => {
    // 40 个 ASCII 字符：40 * 8 + 24 = 344（表头 26 不占优）
    const forty = 's'.repeat(40)
    const wrapper = await mountRows([row({ order_id: 1, strategy_id: forty })])
    expect(headerWidthOf(wrapper, '.td-order__col--strategy')).toBe('344px')
    expect(rowCell(wrapper, '.td-order__col--strategy').style.width).toBe('344px')
    wrapper.unmount()

    // 80 个 ASCII 字符：80 * 8 + 24 = 664，夹到自适应上限 640
    const eighty = 's'.repeat(80)
    const capped = await mountRows([row({ order_id: 1, strategy_id: eighty })])
    expect(headerWidthOf(capped, '.td-order__col--strategy')).toBe('640px')
    expect(rowCell(capped, '.td-order__col--strategy').style.width).toBe('640px')
    capped.unmount()
  })

  it('超 640 截断时数据单元格给 title 全文；未截断不给 title（含原无条件 title 的合约列）', async () => {
    const longStrategy = 's'.repeat(80)
    const longInstrument = 'i'.repeat(80)
    const truncated = await mountRows([
      row({ order_id: 1, strategy_id: longStrategy, instrument_id: longInstrument }),
    ])
    expect(headerWidthOf(truncated, '.td-order__col--strategy')).toBe('640px')
    expect(truncated.find('.stub-row .td-order__col--strategy').attributes('title')).toBe(longStrategy)
    // 合约列保留既有悬停信息：截断时给「合约 · 交易所」，未截断不给 title
    expect(truncated.find('.stub-row .td-order__col--instrument').attributes('title'))
      .toBe(`${longInstrument} · SHFE`)
    // 短值列未截断：不给 title
    expect(truncated.find('.stub-row .td-order__col--date').attributes('title')).toBeUndefined()
    expect(truncated.find('.stub-row .td-order__col--exchange').attributes('title')).toBeUndefined()
    truncated.unmount()

    // 40 字符恰好落在引擎截断阈值内（40 * 8 = 344 - 24）：未截断 → 无 title；合约列短值同样无 title
    const forty = 's'.repeat(40)
    const fits = await mountRows([row({ order_id: 1, strategy_id: forty })])
    expect(fits.find('.stub-row .td-order__col--strategy').attributes('title')).toBeUndefined()
    expect(fits.find('.stub-row .td-order__col--instrument').attributes('title')).toBeUndefined()
    fits.unmount()
  })

  it('双击列边界重置：清除覆盖、宽度回自适应、持久化 widths 清空', async () => {
    const wrapper = await mountLoaded()
    // 默认两行 strategy = 'stg_demo'（8 ASCII = 64）；max(表头 26, 64) + 24 = 88
    expect(headerWidthOf(wrapper, '.td-order__col--strategy')).toBe('88px')
    expect(rowCell(wrapper, '.td-order__col--strategy').style.width).toBe('88px')

    const handle = wrapper.find('[data-test="td-orders-resize-strategy"]')
    await handle.trigger('keydown', { key: 'ArrowRight' })
    await nextTick()
    expect(headerWidthOf(wrapper, '.td-order__col--strategy')).toBe('104px')
    expect(rowCell(wrapper, '.td-order__col--strategy').style.width).toBe('104px')
    expect(storedOrdersState().widths).toEqual({ strategy: 104 })

    await wrapper.find('[data-test="td-orders-resize-strategy"]').trigger('dblclick')
    await nextTick()
    expect(headerWidthOf(wrapper, '.td-order__col--strategy')).toBe('88px')
    expect(rowCell(wrapper, '.td-order__col--strategy').style.width).toBe('88px')
    expect(storedOrdersState().widths).toEqual({})
    wrapper.unmount()
  })

  it('覆盖不随新数据变化：已覆盖列保持覆盖值，未覆盖列随新内容自适应', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([
      row({ order_id: 1, strategy_id: 'stg_demo', instrument_id: 'rb2601' }),
    ]))
    const wrapper = mount(OrdersTab, { props: props() })
    await flushPromises()
    // strategy：max(表头 26, 'stg_demo' 64) + 24 = 88；instrument：max(表头 26, 'rb2601' 48) + 24 = 72
    expect(headerWidthOf(wrapper, '.td-order__col--strategy')).toBe('88px')
    expect(headerWidthOf(wrapper, '.td-order__col--instrument')).toBe('72px')

    // 键盘覆盖 strategy：88 + 16 = 104
    await wrapper.find('[data-test="td-orders-resize-strategy"]').trigger('keydown', { key: 'ArrowRight' })
    await nextTick()
    expect(headerWidthOf(wrapper, '.td-order__col--strategy')).toBe('104px')

    // 切换交易日触发重拉，新数据更长：strategy 80 字符（自适应应夹 640）、instrument 40 字符（344）
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([
      row({ order_id: 10, date: '20261010', strategy_id: 's'.repeat(80), instrument_id: 'x'.repeat(40) }),
    ]))
    await wrapper.setProps({ date: '20261010' })
    await flushPromises()
    expect(wrapper.findAll('.stub-row')).toHaveLength(1)

    // 已覆盖列不被新内容自适应拉宽
    expect(headerWidthOf(wrapper, '.td-order__col--strategy')).toBe('104px')
    expect(rowCell(wrapper, '.td-order__col--strategy').style.width).toBe('104px')
    expect(storedOrdersState().widths).toEqual({ strategy: 104 })
    // 未覆盖列随新内容重新测宽：40 * 8 + 24 = 344
    expect(headerWidthOf(wrapper, '.td-order__col--instrument')).toBe('344px')
    expect(rowCell(wrapper, '.td-order__col--instrument').style.width).toBe('344px')
    wrapper.unmount()
  })

  it('行首选择列固定 24px 工具列：无行内宽度、无列宽手柄、不参与列设置', async () => {
    const wrapper = await mountLoaded()
    const headerSelect = wrapper.find('.td-orders__header .td-order__col--select')
    const rowSelect = wrapper.find('.stub-row .td-order__col--select')
    expect(headerSelect.exists()).toBe(true)
    expect(rowSelect.exists()).toBe(true)
    expect((headerSelect.element as HTMLElement).style.width).toBe('')
    expect((rowSelect.element as HTMLElement).style.width).toBe('')

    // 不在 COLUMNS 里：没有列宽手柄，也不是列设置的一列
    expect(headerSelect.findAll('[data-test^="td-orders-resize-"]')).toHaveLength(0)
    expect(headerColumnKeys(wrapper)).not.toContain('select')
    expect(headerColumnKeys(wrapper)).toHaveLength(15)

    // 源码规则：固定 24px（jsdom 不注入 scoped 样式：规则文本断言同 #793）
    expect(styleRuleBody('.td-order__col--select')).toContain('flex: 0 0 24px')
    wrapper.unmount()
  })
})

// ===== #854：列状态机制（顺序 / 显隐 / 宽度 / 恢复默认 / 重置列宽端到端）=====
describe('OrdersTab（#854 列状态机制）', () => {
  /** 声明顺序（= 默认生效顺序） */
  const DEFAULT_KEYS = [
    'date', 'time', 'account', 'accountId', 'instrument', 'exchange', 'direction',
    'effect', 'price', 'volume', 'traded', 'avg', 'status', 'orderId', 'strategy',
  ]

  /** 价格上移一位后的生效顺序（隐藏「时间」前的完整状态） */
  const PRICE_UP_KEYS = [
    'date', 'time', 'account', 'accountId', 'instrument', 'exchange', 'direction',
    'price', 'effect', 'volume', 'traded', 'avg', 'status', 'orderId', 'strategy',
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
      .findAll('.td-order__col')
      .filter(cell => !cell.classes().includes('td-order__col--select'))
      .map(cell => (cell.element as HTMLElement).style.order)
  }

  function headerOrders(wrapper: ReturnType<typeof mount>): string[] {
    return wrapper.findAll('.td-orders__header .td-order__col--head')
      .map(cell => (cell.element as HTMLElement).style.order)
  }

  function storedOrdersState(): Record<string, unknown> {
    return JSON.parse(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}')['trading-data:orders']
  }

  it('工具条「列」按钮打开对话框：面板行 = 生效顺序的全部列（含隐藏列）', async () => {
    const wrapper = await mountLoaded()
    expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)

    await openColumnSettings(wrapper)
    expect(bodyDom().get('.ds-dialog__title').text()).toBe('列设置')
    // 面板共 15 行，行顺序 = 生效顺序（= 表头顺序）
    expect(dialogColumnKeys()).toEqual(DEFAULT_KEYS)
    expect(bodyDom().findAll('[data-test^="td-column-row-"]')).toHaveLength(15)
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
    expect(wrapper.find('.td-orders__header .td-order__col--time').exists()).toBe(false)
    const timeCell = wrapper.find('.stub-row .td-order__col--time').element as HTMLElement
    expect(timeCell.style.display).toBe('none')
    // 面板行仍在（含隐藏列），否则用户没有任何入口把它勾回来
    expect(bodyDom().find('[data-test="td-column-row-time"]').exists()).toBe(true)
    // 一次读写：顺序（含隐藏列）与显隐在同一个状态对象里
    expect(storedOrdersState()).toMatchObject({
      version: TABLE_COLUMN_STATE_VERSION,
      order: DEFAULT_KEYS,
    })
    expect((storedOrdersState().visible as string[])).not.toContain('time')

    // 勾回：表头与数据行立即恢复
    await bodyDom().get('[data-test="td-column-visible-time"]').trigger('change')
    await nextTick()
    expect(wrapper.find('.td-orders__header .td-order__col--time').exists()).toBe(true)
    expect((wrapper.find('.stub-row .td-order__col--time').element as HTMLElement).style.display)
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
      Array.from({ length: 15 }, (_, index) => String(index + 1)),
    )

    // 下移回原位：三处一起回到默认顺序
    await bodyDom().get('[data-test="td-column-down-price"]').trigger('click')
    await nextTick()
    expect(dialogColumnKeys()).toEqual(DEFAULT_KEYS)
    expect(headerColumnKeys(wrapper)).toEqual(DEFAULT_KEYS)
    wrapper.unmount()
  })

  it('顺序与显隐持久化：重挂载后保持（同一个对象，一次读写）', async () => {
    const wrapper = await mountLoaded()
    await openColumnSettings(wrapper)
    await bodyDom().get('[data-test="td-column-visible-time"]').trigger('change')
    await bodyDom().get('[data-test="td-column-up-price"]').trigger('click')
    await nextTick()
    const visibleAfter = headerColumnKeys(wrapper)
    wrapper.unmount()

    // 重挂载（= 刷新页面）：状态从同一个键读回
    const refreshed = await mountLoaded()
    expect(headerColumnKeys(refreshed)).toEqual(visibleAfter)
    expect(refreshed.find('.td-orders__header .td-order__col--time').exists()).toBe(false)
    await openColumnSettings(refreshed)
    expect(dialogColumnKeys()).toEqual(PRICE_UP_KEYS)
    // 旧列宽键不参与新状态（避免两套持久化并存）
    expect(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY)).toBeNull()
    refreshed.unmount()
  })

  it('导出列顺序跟随生效顺序，且隐藏列仍在导出里（恒为全列）', async () => {
    vi.useRealTimers()
    download = installDownloadStub()
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 1 })]))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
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
    // 顺序 = 生效顺序（价格已上移到方向之后）；恒 15 列（被隐藏的「时间」仍在导出里）
    expect(labels).toEqual([
      '日期', '时间', '账户名称', '账户 ID', '合约', '交易所', '方向',
      '价格', '开平', '数量', '已成交', '成交均价', '状态', '委托号', '策略ID',
    ])
    expect(labels).toHaveLength(15)
    wrapper.unmount()
  })

  it('恢复默认：直接执行（无二次确认）+ toast 撤销入口可回到恢复前状态', async () => {
    const wrapper = await mountLoaded()
    await openColumnSettings(wrapper)
    await bodyDom().get('[data-test="td-column-visible-time"]').trigger('change')
    await bodyDom().get('[data-test="td-column-up-price"]').trigger('click')
    await nextTick()
    const previousKeys = dialogColumnKeys()
    expect(wrapper.find('.td-orders__header .td-order__col--time').exists()).toBe(false)

    await bodyDom().get('[data-test="td-column-restore-defaults"]').trigger('click')
    await nextTick()
    // 直接执行：面板仍只有这一层对话框（没有确认弹窗），状态已回默认
    expect(bodyDom().findAll('[role="dialog"]')).toHaveLength(1)
    expect(dialogColumnKeys()).toEqual(DEFAULT_KEYS)
    expect(wrapper.find('.td-orders__header .td-order__col--time').exists()).toBe(true)
    expect(storedOrdersState()).toMatchObject({ order: DEFAULT_KEYS, visible: DEFAULT_KEYS })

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
    expect(wrapper.find('.td-orders__header .td-order__col--time').exists()).toBe(false)
    expect(toast.items).toHaveLength(0)
    wrapper.unmount()
  })

  it('重置列宽：清空宽度覆盖、回到默认宽度，顺序与显隐保留', async () => {
    const wrapper = await mountLoaded()
    const startWidth = dateHeaderWidth(wrapper.element)
    const resizer = wrapper.find('[data-test="td-orders-resize-date"]')
    resizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 160 }))
    window.dispatchEvent(new MouseEvent('mouseup'))
    await nextTick()
    expect(dateHeaderWidth(wrapper.element)).toBe(startWidth + 60)

    await openColumnSettings(wrapper)
    const resetButton = bodyDom().get('[data-test="td-column-reset-widths"]')
    expect(resetButton.attributes('disabled')).toBeUndefined()
    await resetButton.trigger('click')
    await nextTick()

    expect(dateHeaderWidth(wrapper.element)).toBe(startWidth)
    // 按钮回到禁用态（没有覆盖可重置）
    expect(bodyDom().get('[data-test="td-column-reset-widths"]').attributes('disabled')).toBeDefined()
    expect(storedOrdersState()).toMatchObject({
      widths: {},
      order: DEFAULT_KEYS,
      visible: DEFAULT_KEYS,
    })
    wrapper.unmount()
  })
})

// ===== #859：列偏好跨设备同步（顺序 / 显隐跟人走；列宽只留本设备）=====
describe('OrdersTab（#859 列偏好跨设备同步）', () => {
  /** 远端下发的服务端顺序（价格提前、时间隐藏）——服务端有该页面条目时以它为准 */
  const VIEW_ORDER = [
    'price', 'date', 'time', 'account', 'accountId', 'instrument', 'exchange', 'direction',
    'effect', 'volume', 'traded', 'avg', 'status', 'orderId', 'strategy',
  ]
  const VIEW_VISIBLE = VIEW_ORDER.filter(key => key !== 'time')

  /** 当前登录用户（getUserId 的默认来源 = auth store 的 user.id） */
  function loginAs(id: number): void {
    useAuthStore().user = {
      id,
      username: 'viewer',
      display_name: 'Viewer',
      email: '',
      role: 'user',
      status: 'online',
      created_at: '2026-01-01T00:00:00Z',
    } satisfies User
  }

  function mockRemote(value: Record<string, unknown> | null): void {
    vi.mocked(userPreferencesApi.get).mockResolvedValue({
      ok: true,
      key: 'table-column-state',
      value,
      version: TABLE_COLUMN_STATE_VERSION,
      updated_at: value === null ? null : '2026-12-14T12:34:56Z',
    })
    vi.mocked(userPreferencesApi.put).mockResolvedValue({
      ok: true,
      key: 'table-column-state',
      value: null,
      version: TABLE_COLUMN_STATE_VERSION,
      updated_at: null,
    })
  }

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

  it('登录用户挂载：远端到达后按服务端顺序 / 显隐生效，hydrate 回声不回写远端', async () => {
    loginAs(7)
    mockRemote({ 'trading-data:orders': { order: VIEW_ORDER, visible: VIEW_VISIBLE } })
    const wrapper = await mountLoaded()
    await flushPromises()

    // 服务端有该页面条目 → 以服务端为准（经 hydrate → 同一套 normalize）
    await wrapper.get('[data-test="td-open-column-settings"]').trigger('click')
    expect(dialogColumnKeys()).toEqual(VIEW_ORDER)
    // 远端显隐生效：时间列不渲染，价格列仍在
    expect(wrapper.find('.td-orders__header .td-order__col--time').exists()).toBe(false)
    expect(wrapper.find('.td-orders__header .td-order__col--price').exists()).toBe(true)

    // hydrate 触发的本地写回是回声：服务端值本来就等于它，不得再 PUT
    expect(userPreferencesApi.put).not.toHaveBeenCalled()

    // 本地状态写进「按用户命名空间」的键；无后缀旧键不被触碰（换用户不串配置）
    const namespaced = JSON.parse(
      localStorage.getItem(`${TABLE_COLUMN_STATE_STORAGE_KEY}:7`) ?? '{}',
    )
    expect(namespaced['trading-data:orders']).toMatchObject({
      version: TABLE_COLUMN_STATE_VERSION,
      order: VIEW_ORDER,
      visible: VIEW_VISIBLE,
    })
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBeNull()
    wrapper.unmount()
  })

  it('远端 hydrate 后用户上移一列：上行补丁只含 order / visible，本地写命名空间键', async () => {
    loginAs(7)
    mockRemote({ 'trading-data:orders': { order: VIEW_ORDER, visible: VIEW_VISIBLE } })
    const wrapper = await mountLoaded()
    await flushPromises()

    await wrapper.get('[data-test="td-open-column-settings"]').trigger('click')
    await bodyDom().get('[data-test="td-column-up-date"]').trigger('click')
    await flushPromises()

    // 价格 -> 日期互换后的顺序：date 前移到第一位
    const movedOrder = ['date', 'price', ...VIEW_ORDER.slice(2)]
    const movedVisible = movedOrder.filter(key => VIEW_VISIBLE.includes(key))
    expect(userPreferencesApi.put).toHaveBeenCalledTimes(1)
    const [key, patch] = vi.mocked(userPreferencesApi.put).mock.calls[0] as [
      string,
      Record<string, unknown>,
    ]
    expect(key).toBe('table-column-state')
    expect(patch).toEqual({
      'trading-data:orders': { order: movedOrder, visible: movedVisible },
    })
    // 列宽永不进上行请求（服务端对 widths 回 400）
    expect(JSON.stringify(patch)).not.toContain('widths')

    const namespaced = JSON.parse(
      localStorage.getItem(`${TABLE_COLUMN_STATE_STORAGE_KEY}:7`) ?? '{}',
    )
    expect(namespaced['trading-data:orders']).toMatchObject({
      order: movedOrder,
      visible: movedVisible,
    })
    wrapper.unmount()
  })

  it('无登录用户：不发偏好请求，仍写无后缀旧键（#858 本地路径不变）', async () => {
    const wrapper = await mountLoaded()
    await flushPromises()

    expect(userPreferencesApi.get).not.toHaveBeenCalled()

    await wrapper.get('[data-test="td-open-column-settings"]').trigger('click')
    // 默认顺序里 date 已是首列（上移按钮禁用），用价格列上移制造一次真实写入
    await bodyDom().get('[data-test="td-column-up-price"]').trigger('click')
    await flushPromises()

    expect(userPreferencesApi.put).not.toHaveBeenCalled()
    expect(localStorage.getItem(`${TABLE_COLUMN_STATE_STORAGE_KEY}:7`)).toBeNull()
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).not.toBeNull()
    wrapper.unmount()
  })
})

// ===== #1370：行排序（游标分页表走服务端 sort/dir：切换重查并重置游标 / 虚拟列表位置 / 选择）=====
describe('OrdersTab 行排序（#1370，服务端 sort/dir）', () => {
  /** 行排序本机存储键的字面值（独立于实现常量做 oracle） */
  const ROW_SORT_STORAGE_KEY = 'dztrader:table-row-sort:v1'
  const PAGE_ID = 'trading-data:orders'
  const ORDER_KEYS = [
    'date', 'time', 'account', 'accountId', 'instrument', 'exchange', 'direction',
    'effect', 'price', 'volume', 'traded', 'avg', 'status', 'orderId', 'strategy',
  ] as const
  const ORDER_LABELS: Record<string, string> = {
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
    traded: '已成交',
    avg: '成交均价',
    status: '状态',
    orderId: '委托号',
    strategy: '策略ID',
  }
  /** 列 key → 服务端 `sort` 白名单字段（#1370 拍板；账户名称 / 账户 ID 都映射 account_id） */
  const ORDER_SORT_FIELDS: ReadonlyArray<readonly [string, string]> = [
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
    ['traded', 'volume_traded'],
    ['avg', 'avg_price'],
    ['status', 'status'],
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

  async function mountOrders(): Promise<ReturnType<typeof mount>> {
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()
    return wrapper
  }

  /** 当前渲染行序（委托号，来自 stub 行的 data-order-id） */
  function orderIds(wrapper: ReturnType<typeof mount>): string[] {
    return wrapper.findAll('.stub-row').map(node => node.attributes('data-order-id') ?? '')
  }

  /** 表头数据列格（`role="columnheader"`）：由该列排序按钮反查 */
  function headerCellOf(wrapper: ReturnType<typeof mount>, key: string): HTMLElement {
    const button = wrapper.find(`[data-test="td-orders-sort-${key}"]`)
    expect(button.exists(), `缺少 ${key} 的排序按钮`).toBe(true)
    const cell = button.element.closest('[role="columnheader"]')
    expect(cell, `缺少 ${key} 的列头`).not.toBeNull()
    return cell as HTMLElement
  }

  function indicatorOf(wrapper: ReturnType<typeof mount>, key: string): string {
    return wrapper.get(`[data-test="td-orders-sort-${key}"] .ds-sort-header__indicator`).text()
  }

  async function clickSort(wrapper: ReturnType<typeof mount>, key: string): Promise<void> {
    const button = wrapper.find(`[data-test="td-orders-sort-${key}"]`)
    expect(button.exists(), `缺少排序列头 ${key}`).toBe(true)
    await button.trigger('click')
    await flushPromises()
  }

  function lastOrderQuery(): Record<string, unknown> {
    const calls = vi.mocked(tdApi.getOrders).mock.calls
    return calls[calls.length - 1]![0] as unknown as Record<string, unknown>
  }

  /**
   * 默认（无 sort）列表顺序 = `sort_key` 字符串降序（契约 rest §2.9.6）：给 mock 默认响应写入
   * 递减的 sort_key，使 mock 数组顺序即默认列表顺序。
   */
  function defaultRows(rows: TdOrderRow[], startRank = 100): TdOrderRow[] {
    return rows.map((item, index) => ({
      ...item,
      sort_key: `k-${String(startRank - index).padStart(6, '0')}`,
    }))
  }

  /**
   * 服务端按 sort/dir 排序后的响应：sort_key 不随 sort 改变（契约 §2.9.6），这里故意让
   * sort_key 降序 = 数组逆序——若前端不保持服务端行序，会被 store 的 mergeTdRows 重排回逆序。
   */
  function sortedRows(rows: TdOrderRow[]): TdOrderRow[] {
    return rows.map((item, index) => ({
      ...item,
      sort_key: `k-${String(index + 1).padStart(6, '0')}`,
    }))
  }

  it('表头与行 ARIA 上下文：15 个数据列都有共享排序按钮、role=columnheader 且 aria-sort=none；选择列无排序入口', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([
      row({ order_id: 1 }),
      row({ order_id: 2 }),
    ]))
    const wrapper = await mountOrders()
    expect(wrapper.get('.td-orders__grid').attributes('role')).toBe('table')
    const header = wrapper.get('.td-orders__header')
    expect(header.attributes('role')).toBe('row')
    expect(wrapper.get('.td-orders__body').attributes('role')).toBe('rowgroup')

    // 行首选择列是工具列：有 role=columnheader，但不可排（无 aria-sort、无排序按钮）
    const select = header.get('.td-order__col--select')
    expect(select.attributes('role')).toBe('columnheader')
    expect(select.attributes('aria-sort')).toBeUndefined()
    expect(select.find('.ds-sort-header').exists()).toBe(false)
    expect(select.findAll('button')).toHaveLength(0)

    const dataHeaders = header.findAll('.td-order__col--head')
    expect(dataHeaders).toHaveLength(ORDER_KEYS.length)
    for (const [index, key] of ORDER_KEYS.entries()) {
      const cell = dataHeaders[index]!
      expect(cell.attributes('role')).toBe('columnheader')
      expect(cell.attributes('aria-sort')).toBe('none')
      const sortButton = cell.find(`[data-test="td-orders-sort-${key}"]`)
      expect(sortButton.exists(), `缺少 ${key} 的排序按钮`).toBe(true)
      expect(sortButton.element.tagName).toBe('BUTTON')
      expect(sortButton.classes()).toContain('ds-sort-header')
      expect(sortButton.attributes('type')).toBe('button')
      expect(sortButton.attributes('title')).toBe('点击排序：升序 → 降序 → 默认')
      expect(sortButton.get('.ds-sort-header__label').text()).toBe(ORDER_LABELS[key])
      expect(sortButton.get('.ds-sort-header__indicator').text()).toBe('')
      // 列宽手柄与排序按钮同级：手柄不在按钮内，二者直接挂在列头格下
      const resizer = cell.find(`[data-test="td-orders-resize-${key}"]`)
      expect(resizer.exists()).toBe(true)
      expect(resizer.classes()).toContain('ds-col-resizer')
      expect(sortButton.find('.ds-col-resizer').exists()).toBe(false)
      expect(sortButton.element.parentElement).toBe(cell.element)
      expect(resizer.element.parentElement).toBe(cell.element)
    }
    // 整个表头只有 15 个排序按钮（选择列没有）
    expect(header.findAll('button.ds-sort-header')).toHaveLength(ORDER_KEYS.length)

    // 数据行 / 单元格同样补齐 table 语义；账户名称的 cell 容器不吞掉 TdAccountCell 的按钮语义
    const dataRows = wrapper.findAll('.td-order')
    expect(dataRows).toHaveLength(2)
    for (const dataRow of dataRows) {
      expect(dataRow.attributes('role')).toBe('row')
      expect(dataRow.findAll('[role="cell"]')).toHaveLength(ORDER_KEYS.length + 1)
      const accountWrap = dataRow.get('.td-order__cell-role')
      expect(accountWrap.attributes('role')).toBe('cell')
      expect(accountWrap.get('button.td-account-cell').attributes('role')).toBeUndefined()
      expect(accountWrap.get('.td-order__col--account').element)
        .toBe(accountWrap.get('button.td-account-cell').element)
    }
    wrapper.unmount()
  })

  it('三态循环：asc → desc → 取消；每次切换触发重查且不带 cursor；请求带 sort/dir 并替换渲染行序', async () => {
    vi.mocked(tdApi.getOrders)
      .mockResolvedValueOnce(listResponse(defaultRows([
        row({ order_id: 1, price: 9 }),
        row({ order_id: 2, price: 5 }),
        row({ order_id: 3, price: 1 }),
      ], 10)))
      .mockResolvedValueOnce(listResponse(sortedRows([
        row({ order_id: 3, price: 1 }),
        row({ order_id: 2, price: 5 }),
        row({ order_id: 1, price: 9 }),
      ])))
      .mockResolvedValueOnce(listResponse(sortedRows([
        row({ order_id: 1, price: 9 }),
        row({ order_id: 2, price: 5 }),
        row({ order_id: 3, price: 1 }),
      ])))
      .mockResolvedValueOnce(listResponse(defaultRows([
        row({ order_id: 2 }),
        row({ order_id: 1 }),
        row({ order_id: 3 }),
      ], 10)))
    const wrapper = await mountOrders()
    expect(orderIds(wrapper)).toEqual(['1', '2', '3'])
    expect(headerCellOf(wrapper, 'price').getAttribute('aria-sort')).toBe('none')
    expect(indicatorOf(wrapper, 'price')).toBe('')

    // 第一次点击：按价格升序重查（新首页请求不带 cursor），渲染服务端返回顺序
    await clickSort(wrapper, 'price')
    expect(tdApi.getOrders).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'price', dir: 'asc' })
    expect(lastOrderQuery()).not.toHaveProperty('cursor')
    expect(headerCellOf(wrapper, 'price').getAttribute('aria-sort')).toBe('ascending')
    expect(indicatorOf(wrapper, 'price')).toBe('▲')
    expect(orderIds(wrapper)).toEqual(['3', '2', '1'])
    expect(headerCellOf(wrapper, 'volume').getAttribute('aria-sort')).toBe('none')

    // 第二次点击：降序重查（新首页请求不带 cursor）
    await clickSort(wrapper, 'price')
    expect(tdApi.getOrders).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'price', dir: 'desc' })
    expect(lastOrderQuery()).not.toHaveProperty('cursor')
    expect(headerCellOf(wrapper, 'price').getAttribute('aria-sort')).toBe('descending')
    expect(indicatorOf(wrapper, 'price')).toBe('▼')
    expect(orderIds(wrapper)).toEqual(['1', '2', '3'])

    // 第三次点击：取消回默认序，请求不带 sort / dir，也不带 cursor
    await clickSort(wrapper, 'price')
    const cancelQuery = lastOrderQuery()
    expect(cancelQuery).toEqual(BASE_QUERY)
    expect('sort' in cancelQuery).toBe(false)
    expect('dir' in cancelQuery).toBe(false)
    expect('cursor' in cancelQuery).toBe(false)
    expect(headerCellOf(wrapper, 'price').getAttribute('aria-sort')).toBe('none')
    expect(indicatorOf(wrapper, 'price')).toBe('')
    expect(orderIds(wrapper)).toEqual(['2', '1', '3'])
    wrapper.unmount()
  })

  it('加载更多后切换排序：新首页请求不带 cursor、旧游标不使用、已选行清空、虚拟列表回顶、渲染新页数据', async () => {
    vi.mocked(tdApi.getOrders)
      .mockResolvedValueOnce(listResponse(defaultRows([
        row({ order_id: 1 }),
        row({ order_id: 2 }),
      ], 10), { next_cursor: 'c1' }))
      .mockResolvedValueOnce(listResponse(defaultRows([row({ order_id: 3 })], 5), { next_cursor: 'c2' }))
      .mockResolvedValueOnce(listResponse(sortedRows([
        row({ order_id: 4, price: 1 }),
        row({ order_id: 5, price: 2 }),
      ]), { next_cursor: null }))
    const wrapper = await mountOrders()
    expect(tdApi.getOrders).toHaveBeenCalledTimes(1)

    // 先翻到第二页（带旧游标 c1）
    await wrapper.get('[data-test="stub-scroll-end"]').trigger('click')
    await flushPromises()
    expect(tdApi.getOrders).toHaveBeenLastCalledWith({ ...BASE_QUERY, cursor: 'c1' })
    expect(orderIds(wrapper)).toEqual(['1', '2', '3'])

    // 选中一行
    const firstCheckbox = wrapper.find('[data-test="td-order-select"]')
    expect((firstCheckbox.element as HTMLInputElement).checked).toBe(false)
    await firstCheckbox.trigger('change')
    await nextTick()
    expect((firstCheckbox.element as HTMLInputElement).checked).toBe(true)
    scrollToItem.mockClear()

    // 切换排序：清选择 + 虚拟列表回顶 + resetAndReload（不带旧游标）
    await clickSort(wrapper, 'price')
    expect(tdApi.getOrders).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'price', dir: 'asc' })
    expect(lastOrderQuery()).not.toHaveProperty('cursor')
    expect(scrollToItem).toHaveBeenCalledWith(0)
    expect(orderIds(wrapper)).toEqual(['4', '5'])
    expect(wrapper.findAll('[data-test="td-order-select"]')
      .every(box => !(box.element as HTMLInputElement).checked)).toBe(true)

    // 新首页 next_cursor=null：再次滚到底不使用旧游标 c2 / 不追加旧页数据
    const callsAfterSort = vi.mocked(tdApi.getOrders).mock.calls.length
    await wrapper.get('[data-test="stub-scroll-end"]').trigger('click')
    await flushPromises()
    expect(tdApi.getOrders).toHaveBeenCalledTimes(callsAfterSort)
    expect(orderIds(wrapper)).toEqual(['4', '5'])
    wrapper.unmount()
  })

  it('加载更多 / 自动加载：排序激活时翻页带 cursor + sort + dir 并按服务端顺序追加；取消排序后翻页不带 sort/dir', async () => {
    vi.mocked(tdApi.getOrders)
      .mockResolvedValueOnce(listResponse(defaultRows([
        row({ order_id: 2, price: 5 }),
        row({ order_id: 1, price: 9 }),
      ], 10), { next_cursor: 'c1' }))
      .mockResolvedValueOnce(listResponse(sortedRows([
        row({ order_id: 1, price: 1 }),
        row({ order_id: 2, price: 2 }),
      ]), { next_cursor: 'c2' }))
      .mockResolvedValueOnce(listResponse(sortedRows([
        row({ order_id: 3, price: 3 }),
        row({ order_id: 4, price: 4 }),
      ]), { next_cursor: null }))
      .mockResolvedValueOnce(listResponse(sortedRows([
        row({ order_id: 4, price: 4 }),
        row({ order_id: 3, price: 3 }),
        row({ order_id: 2, price: 2 }),
        row({ order_id: 1, price: 1 }),
      ]), { next_cursor: 'd1' }))
      .mockResolvedValueOnce(listResponse(sortedRows([row({ order_id: 5, price: 0 })]), { next_cursor: null }))
      .mockResolvedValueOnce(listResponse(defaultRows([
        row({ order_id: 2 }),
        row({ order_id: 1 }),
      ], 10), { next_cursor: 'n1' }))
      .mockResolvedValueOnce(listResponse(defaultRows([row({ order_id: 9 })], 5), { next_cursor: null }))
    const wrapper = await mountOrders()
    expect(tdApi.getOrders).toHaveBeenCalledTimes(1)

    // 开启升序排序：重查首页
    await clickSort(wrapper, 'price')
    expect(tdApi.getOrders).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'price', dir: 'asc' })
    expect(orderIds(wrapper)).toEqual(['1', '2'])

    // 自动加载下一页：带 cursor + sort + dir；追加服务端返回顺序、不重复不遗漏
    await wrapper.get('[data-test="stub-scroll-end"]').trigger('click')
    await flushPromises()
    expect(tdApi.getOrders).toHaveBeenLastCalledWith({
      ...BASE_QUERY,
      cursor: 'c2',
      sort: 'price',
      dir: 'asc',
    })
    expect(orderIds(wrapper)).toEqual(['1', '2', '3', '4'])

    // 切到降序（新首页无 cursor），再翻页仍带 cursor + sort + dir
    await clickSort(wrapper, 'price')
    expect(tdApi.getOrders).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'price', dir: 'desc' })
    expect(lastOrderQuery()).not.toHaveProperty('cursor')
    expect(orderIds(wrapper)).toEqual(['4', '3', '2', '1'])
    await wrapper.get('[data-test="stub-scroll-end"]').trigger('click')
    await flushPromises()
    expect(tdApi.getOrders).toHaveBeenLastCalledWith({
      ...BASE_QUERY,
      cursor: 'd1',
      sort: 'price',
      dir: 'desc',
    })
    expect(orderIds(wrapper)).toEqual(['4', '3', '2', '1', '5'])

    // 取消排序：默认首页请求无 sort / dir / cursor；之后翻页也不带 sort / dir
    await clickSort(wrapper, 'price')
    const cancelQuery = lastOrderQuery()
    expect(cancelQuery).toEqual(BASE_QUERY)
    expect('sort' in cancelQuery).toBe(false)
    expect('dir' in cancelQuery).toBe(false)
    expect(orderIds(wrapper)).toEqual(['2', '1'])
    await wrapper.get('[data-test="stub-scroll-end"]').trigger('click')
    await flushPromises()
    const defaultPage2 = lastOrderQuery()
    expect(defaultPage2).toEqual({ ...BASE_QUERY, cursor: 'n1' })
    expect('sort' in defaultPage2).toBe(false)
    expect('dir' in defaultPage2).toBe(false)
    expect(orderIds(wrapper)).toEqual(['2', '1', '9'])
    wrapper.unmount()
  })

  it('持久化：登录用户按 dztrader:table-row-sort:v1:<user_id> 恢复排序 → 首个请求带 sort/dir 且不带 cursor；点击后写新状态', async () => {
    signInAs(7)
    localStorage.setItem(
      `${ROW_SORT_STORAGE_KEY}:7`,
      `{"${PAGE_ID}":{"key":"price","dir":"desc"}}`)
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([
      ...sortedRows([
        row({ order_id: 3, price: 1 }),
        row({ order_id: 2, price: 5 }),
        row({ order_id: 1, price: 9 }),
      ]),
    ]))
    const wrapper = await mountOrders()
    expect(tdApi.getOrders).toHaveBeenCalledTimes(1)
    expect(tdApi.getOrders).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'price', dir: 'desc' })
    expect(lastOrderQuery()).not.toHaveProperty('cursor')
    expect(headerCellOf(wrapper, 'price').getAttribute('aria-sort')).toBe('descending')
    expect(indicatorOf(wrapper, 'price')).toBe('▼')
    expect(orderIds(wrapper)).toEqual(['3', '2', '1'])
    expect(localStorage.getItem(`${ROW_SORT_STORAGE_KEY}:7`)).toBe(
      `{"${PAGE_ID}":{"key":"price","dir":"desc"}}`)
    expect(localStorage.getItem(ROW_SORT_STORAGE_KEY)).toBeNull()
    // 排序不写列状态存储
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBeNull()
    expect(localStorage.getItem(`${TABLE_COLUMN_STATE_STORAGE_KEY}:7`)).toBeNull()

    // 点击同列：desc → 取消（无 sort/dir 请求；本机条目清除）
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([
      ...defaultRows([
        row({ order_id: 2 }),
        row({ order_id: 1 }),
      ], 10),
    ]))
    await clickSort(wrapper, 'price')
    expect(tdApi.getOrders).toHaveBeenLastCalledWith(BASE_QUERY)
    expect(orderIds(wrapper)).toEqual(['2', '1'])
    expect(localStorage.getItem(`${ROW_SORT_STORAGE_KEY}:7`)).toBeNull()

    // 再点击：升序 → 落盘 asc
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([
      ...sortedRows([
        row({ order_id: 1 }),
        row({ order_id: 2 }),
      ]),
    ]))
    await clickSort(wrapper, 'price')
    expect(tdApi.getOrders).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'price', dir: 'asc' })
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
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 1 })]))
    const first = await mountOrders()
    expect(tdApi.getOrders).toHaveBeenLastCalledWith(BASE_QUERY)
    const firstQuery = lastOrderQuery()
    expect('sort' in firstQuery).toBe(false)
    expect('dir' in firstQuery).toBe(false)
    expect(headerCellOf(first, 'price').getAttribute('aria-sort')).toBe('none')
    first.unmount()

    localStorage.setItem(
      `${ROW_SORT_STORAGE_KEY}:7`,
      `{"${PAGE_ID}":{"key":"price","dir":"up"}}`)
    vi.mocked(tdApi.getOrders).mockClear()
    const second = await mountOrders()
    expect(tdApi.getOrders).toHaveBeenCalledTimes(1)
    const secondQuery = lastOrderQuery()
    expect(secondQuery).toEqual(BASE_QUERY)
    expect('sort' in secondQuery).toBe(false)
    expect('dir' in secondQuery).toBe(false)
    second.unmount()
  })

  it('列 key → 服务端白名单字段映射：15 列全覆盖（账户名称 / 账户 ID 同映射 account_id）', async () => {
    expect(ORDER_SORT_FIELDS.map(([key]) => key)).toEqual([...ORDER_KEYS])
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([
      row({ order_id: 1 }),
      row({ order_id: 2 }),
    ]))
    const wrapper = await mountOrders()
    for (const [index, [key, field]] of ORDER_SORT_FIELDS.entries()) {
      await clickSort(wrapper, key)
      const query = vi.mocked(tdApi.getOrders).mock.calls[index + 1]![0] as unknown as Record<string, unknown>
      expect(query.sort, `${key} 列应映射到 ${field}`).toBe(field)
      expect(query.dir).toBe('asc')
      expect(query).not.toHaveProperty('cursor')
    }
    expect(tdApi.getOrders).toHaveBeenCalledTimes(ORDER_SORT_FIELDS.length + 1)
    wrapper.unmount()
  })

  it('排序只改行序：列顺序 / 显隐 / 列宽 / 列状态存储均不变；取消回默认请求（无 sort/dir）与默认响应顺序', async () => {
    const seedOrder = [
      'price', 'date', 'time', 'account', 'accountId', 'instrument', 'exchange', 'direction',
      'effect', 'volume', 'traded', 'avg', 'status', 'orderId', 'strategy',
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
    vi.mocked(tdApi.getOrders)
      .mockResolvedValueOnce(listResponse(defaultRows([
        row({ order_id: 1, price: 9 }),
        row({ order_id: 2, price: 5 }),
        row({ order_id: 3, price: 1 }),
      ], 10)))
      .mockResolvedValueOnce(listResponse(sortedRows([
        row({ order_id: 3, price: 1 }),
        row({ order_id: 2, price: 5 }),
        row({ order_id: 1, price: 9 }),
      ])))
      .mockResolvedValueOnce(listResponse(sortedRows([
        row({ order_id: 1 }),
        row({ order_id: 2 }),
        row({ order_id: 3 }),
      ])))
      .mockResolvedValueOnce(listResponse(defaultRows([
        row({ order_id: 2 }),
        row({ order_id: 1 }),
        row({ order_id: 3 }),
      ], 10)))
    const wrapper = await mountOrders()
    expect(orderIds(wrapper)).toEqual(['1', '2', '3'])
    expect(headerColumnKeys(wrapper)).toEqual(seedVisible)
    expect(headerCellOf(wrapper, 'date').style.width).toBe('180px')
    expect(headerCellOf(wrapper, 'price').style.width).toBe('90px')
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBe(rawBefore)

    // 按价格升序：只改行序；表头列顺序 / 显隐 / 每列宽度 / 列状态存储原样不动
    await clickSort(wrapper, 'price')
    expect(orderIds(wrapper)).toEqual(['3', '2', '1'])
    expect(headerColumnKeys(wrapper)).toEqual(seedVisible)
    expect(headerCellOf(wrapper, 'date').style.width).toBe('180px')
    expect(headerCellOf(wrapper, 'price').style.width).toBe('90px')
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBe(rawBefore)
    expect(Object.keys(JSON.parse(rawBefore)[PAGE_ID]).sort()).toEqual([
      'order', 'version', 'visible', 'widths',
    ])

    // 降序后再取消排序：回默认请求（无 sort/dir）与默认响应顺序，列状态仍不变
    await clickSort(wrapper, 'price')
    expect(tdApi.getOrders).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'price', dir: 'desc' })
    await clickSort(wrapper, 'price')
    expect(tdApi.getOrders).toHaveBeenLastCalledWith(BASE_QUERY)
    expect(orderIds(wrapper)).toEqual(['2', '1', '3'])
    expect(headerColumnKeys(wrapper)).toEqual(seedVisible)
    expect(headerCellOf(wrapper, 'date').style.width).toBe('180px')
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBe(rawBefore)
    wrapper.unmount()
  })

  it('preserveOrder 接线：排序激活保留服务端源顺序；取消排序后回 store 默认 sort_key 降序合并', async () => {
    vi.mocked(tdApi.getOrders)
      .mockResolvedValueOnce(listResponse(defaultRows([
        row({ order_id: 1 }),
        row({ order_id: 2 }),
      ], 10)))
      .mockResolvedValueOnce(listResponse(sortedRows([
        row({ order_id: 2, price: 1 }),
        row({ order_id: 1, price: 2 }),
      ])))
      .mockResolvedValueOnce(listResponse(sortedRows([
        row({ order_id: 1, price: 2 }),
        row({ order_id: 2, price: 1 }),
      ])))
      .mockResolvedValueOnce(listResponse([
        { ...row({ order_id: 3 }), sort_key: 'b' },
        { ...row({ order_id: 1 }), sort_key: 'a' },
        { ...row({ order_id: 2 }), sort_key: 'c' },
      ]))
    const wrapper = await mountOrders()
    expect(orderIds(wrapper)).toEqual(['1', '2'])

    // 升序激活：服务端返回 [2, 1]，其 sort_key 故意逆序——preserveOrder=true 保留服务端顺序
    await clickSort(wrapper, 'price')
    expect(lastOrderQuery()).toMatchObject({ sort: 'price', dir: 'asc' })
    expect(orderIds(wrapper)).toEqual(['2', '1'])
    await clickSort(wrapper, 'price')
    expect(orderIds(wrapper)).toEqual(['1', '2'])

    // 取消排序：请求不带 sort/dir；preserveOrder=false → 回默认 sort_key 降序合并（c, b, a → 2, 3, 1）
    await clickSort(wrapper, 'price')
    expect(lastOrderQuery()).toEqual(BASE_QUERY)
    expect(orderIds(wrapper)).toEqual(['2', '3', '1'])
    wrapper.unmount()
  })
})
