import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { nextTick } from 'vue'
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
import { ApiTimeoutError } from '@/api/client'
import { tdApi } from '@/api/td'
import type { TdHistoryAccountEntry } from '@/api/td'
import type { TdOrderRow } from '@/types/api'

vi.mock('@/api/td', () => ({
  tdApi: { getOrders: vi.fn(), batchCancel: vi.fn() },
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

/** 选中交易日（历史直查作用域） */
const SELECTED_DAY = '20261009'
/** 当前交易日（撤单门控基准日；默认 = 选中日 → 撤单入口可用） */
const TODAY = '20261009'

function meta(overrides: Partial<TdHistoryAccountEntry> = {}): TdHistoryAccountEntry {
  return { account_id: 'acc_a', account_name: '', deleted: false, ...overrides }
}

/** 页面下发的最小 props（与 TradingDataView 实际传入同形，#737） */
function props(overrides: Record<string, unknown> = {}) {
  return {
    date: SELECTED_DAY,
    accountOptions: ['acc_a', 'acc_b'],
    accountMeta: [meta(), meta({ account_id: 'acc_b' })],
    today: TODAY,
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

/**
 * 以管理员身份登录（撤单入口的界面层条件；服务端 403 才是权威边界）。
 *
 * `authStore.isAdmin` 读 `user.role`，而 `user` 由 `localStorage.user_info` 恢复——
 * 因此在挂载**之前**写 localStorage 再 `restoreUser()`，与真实登录后的状态一致。
 */
function seedAdmin(): void {
  localStorage.setItem('user_info', JSON.stringify({ role: 'admin', username: 'admin' }))
  useAuthStore().restoreUser()
}

const LIST_PROPS = props()

describe('OrdersTab 历史直查渲染与交互（#737，契约 rest §2.9）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    __resetTdBatchSchedulerForTests()
    vi.useFakeTimers()
    vi.resetAllMocks()
    scrollToItem.mockClear()
    // 撤单入口仅 admin（契约 rest §2.9.13 预检 1 是权威边界，这里是界面层收敛）：
    // 默认以 admin 身份跑，撤单相关用例才有入口可断言。
    seedAdmin()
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
    expect(text).toContain('交易日 2026-10-09')
    expect(text).toContain('09:00:00')
    expect(text).toContain('acc_a')
    expect(text).toContain('rb2601')
    expect(text).toContain('买')
    expect(text).toContain('开仓')
    expect(text).toContain('3512.5')
    expect(text).toContain('3512.300')
    expect(text).toContain('部分成交')
    wrapper.unmount()
  })

  it('账户列与筛选面板显示 account_name，id 保留在 title；名字是纯展示不影响过滤参数（ADR 0056/#470 AC3）', async () => {
    // 展示名来源之一 = 配置镜像（WS td_rtn_config）；组件按 id 现查
    useTdAccountsStore().applyTdConfig('dztd_ctp', {
      qry_min_interval_ms: 1100,
      accounts: [{ account_id: 'acc_a', account_name: '主账户', enabled: true, ext: { broker_id: '9999', password: '****' } }],
      ext: {},
    })
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 1 })]))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()

    const accountCell = wrapper.find('.stub-row .td-order__col--account')
    expect(accountCell.text()).toBe('主账户')
    // id 保留可查（title），且过滤/请求参数始终是 id
    expect(accountCell.attributes('title')).toBe('acc_a')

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
    expect(wrapper.text()).toContain('交易日 2026-10-08')
    wrapper.unmount()
  })

  // ===== 撤单（#556，仅「今天」可用：#737 安全门控）=====

  it('双击委托行打开撤单对话框，显示这一单（与仪表盘同一行为，仅当天）', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([
      row({ order_id: 42, instrument_id: 'rb2601', status: 'NotTraded' }),
    ]))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()

    await wrapper.find('.td-order').trigger('dblclick')
    await nextTick()

    const dialog = wrapper.find('[role="dialog"]')
    expect(dialog.exists()).toBe(true)
    expect(dialog.text()).toContain('rb2601')
    expect(wrapper.find('[data-test="cancel-order-submit"]').exists()).toBe(true)
    wrapper.unmount()
  })

  it('键盘等效：委托行可聚焦，选中后按 Enter 与双击一致', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 42 })]))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()

    const rowEl = wrapper.find('.td-order')
    expect(rowEl.attributes('tabindex')).toBe('0')

    await rowEl.trigger('keydown', { key: 'Enter' })
    await nextTick()

    expect(wrapper.find('[role="dialog"]').exists()).toBe(true)
    wrapper.unmount()
  })

  it('行内另有可发现的撤单入口（双击不可键盘化，纯键盘用户需要按钮路径）', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 42 })]))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()

    const entry = wrapper.find('[data-test="order-cancel-entry"]')
    expect(entry.exists()).toBe(true)
    expect(entry.element.tagName).toBe('BUTTON')
    expect(entry.attributes('aria-label')).toContain('rb2601')

    await entry.trigger('click')
    await nextTick()
    expect(wrapper.find('[role="dialog"]').exists()).toBe(true)
    wrapper.unmount()
  })

  it('普通用户（非 admin）：无行内入口、行不可聚焦、双击不打开对话框', async () => {
    // 与仪表盘委托面板同一判定（composable 提供 canCancel），两页行为必须一致
    localStorage.setItem('user_info', JSON.stringify({ role: 'user', username: 'op' }))
    useAuthStore().restoreUser()
    try {
      vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 42 })]))
      const wrapper = mount(OrdersTab, { props: LIST_PROPS })
      await flushPromises()

      const rowEl = wrapper.find('.td-order')
      expect(rowEl.attributes('tabindex')).toBeUndefined()
      expect(wrapper.find('[data-test="order-cancel-entry"]').exists()).toBe(false)
      // 表头也不该有「操作」列
      expect(wrapper.text()).not.toContain('操作')

      await rowEl.trigger('dblclick')
      await nextTick()
      expect(wrapper.find('[role="dialog"]').exists()).toBe(false)
      wrapper.unmount()
    } finally {
      seedAdmin()
    }
  })

  it('历史交易日（date != today）：隐藏操作列/撤单入口/批量撤单，双击不打开对话框', async () => {
    // #737 安全门控：历史行只是库里的记录，撤单请求会作用于**当前会话**的真实委托。
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 42, date: '20261008' })]))
    const wrapper = mount(OrdersTab, {
      props: props({ date: '20261008', today: '20261009' }),
    })
    await flushPromises()

    expect(wrapper.text()).not.toContain('操作')
    expect(wrapper.find('[data-test="order-cancel-entry"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-batch-cancel"]').exists()).toBe(false)
    const rowEl = wrapper.find('.td-order')
    expect(rowEl.attributes('tabindex')).toBeUndefined()
    expect(rowEl.attributes('title')).toBeUndefined()

    await rowEl.trigger('dblclick')
    await nextTick()
    expect(wrapper.find('[role="dialog"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('当前交易日无在线账户（today = null）：同样不提供撤单入口', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 42 })]))
    const wrapper = mount(OrdersTab, { props: props({ today: null }) })
    await flushPromises()

    expect(wrapper.find('[data-test="order-cancel-entry"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-batch-cancel"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('不可撤的单也能打开对话框（原因只能在框里说，点了不能没反应）', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([
      row({ order_id: 42, status: 'AllTraded', volume_traded: 2 }),
    ]))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()

    await wrapper.find('.td-order').trigger('dblclick')
    await nextTick()

    expect(wrapper.find('[role="dialog"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="cancel-order-submit"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="cancel-order-blocked"]').text()).toContain('已全部成交')
    wrapper.unmount()
  })

  it('对话框关闭后不再渲染（点关闭按钮）', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 42 })]))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()

    await wrapper.find('.td-order').trigger('dblclick')
    await nextTick()
    expect(wrapper.find('[role="dialog"]').exists()).toBe(true)

    await wrapper.find('[data-test="cancel-order-close"]').trigger('click')
    await nextTick()

    expect(wrapper.find('[role="dialog"]').exists()).toBe(false)
    wrapper.unmount()
  })

  // ===== 批量撤单（合规 5.5.2 / #586 / 契约 rest §2.9.15）=====

  it('批量撤单仅 admin 可见；全选状态下禁用并说明原因', async () => {
    // 范围按**条件**（账户 + 可选合约），而本页的账户条件来源是筛选。全选 = 全部账户，
    // 一键撤掉所有账户的委托误触代价过大 —— 因此全选时按钮 disabled 且 title 说明。
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 42 })]))
    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()

    const entry = wrapper.find('[data-test="td-batch-cancel"]')
    expect(entry.exists()).toBe(true)
    expect(entry.attributes('disabled')).toBeDefined()
    expect(entry.attributes('title')).toContain('单个账户')
    wrapper.unmount()
  })

  it('非 admin 无批量撤单入口', async () => {
    localStorage.setItem('user_info', JSON.stringify({ role: 'user', username: 'op' }))
    useAuthStore().restoreUser()
    try {
      vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 42 })]))
      const wrapper = mount(OrdersTab, { props: LIST_PROPS })
      await flushPromises()
      expect(wrapper.find('[data-test="td-batch-cancel"]').exists()).toBe(false)
      wrapper.unmount()
    } finally {
      seedAdmin()
    }
  })

  it('筛成单个账户后批量撤单可用，响应体按「已受理 n 笔 / 已跳过 m 笔」展示', async () => {
    // 合规留证物要求这条文案形态（契约 rest §2.9.15 / ADR 0070 决策 1「可截图举证」）：
    // `skipped` 必须说成「已结束，无需撤」——跳过是正常竞态，不是失败。
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([
      row({ order_id: 42 }), row({ order_id: 43 }),
    ]))
    vi.mocked(tdApi.batchCancel).mockResolvedValue({
      matched: 4, accepted: 2, skipped: 2, failed: 0, leg_failed: 0,
    })

    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()

    // 筛成单账户：打开筛选面板，取消勾选第二个账户。
    await wrapper.find('[aria-controls="td-order-account-filter"]').trigger('click')
    const boxes = wrapper.findAll('[data-test="td-account-filter"] input[type="checkbox"]')
    const accB = boxes.find(box => box.attributes('title') === 'acc_b')
    expect(accB).toBeTruthy()
    await accB!.setValue(false)
    await flushPromises()

    const entry = wrapper.find('[data-test="td-batch-cancel"]')
    expect(entry.attributes('disabled')).toBeUndefined()
    await entry.trigger('click')
    await flushPromises()

    expect(tdApi.batchCancel).toHaveBeenCalledWith({ account_id: 'acc_a' })
    const result = wrapper.find('[data-test="td-batch-cancel-result"]')
    expect(result.exists()).toBe(true)
    const text = result.text()
    expect(text).toContain('已受理 2 笔')
    expect(text).toContain('已跳过 2 笔')
    expect(text).toContain('已结束，无需撤')
    wrapper.unmount()
  })

  it('批量撤单超时（504）文案是「结果未确认」，不得说成失败', async () => {
    // 契约 rest §1/§2.9.15：504 的语义是**结果不明**——请求可能已发出。说成「失败」会让
    // 用户以为没撤，进而手动重试（重试会对同一批委托重复发撤单请求，端点不幂等）。
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 42 })]))
    vi.mocked(tdApi.batchCancel).mockRejectedValue(
      Object.assign(new Error('timeout'), { status: 504 }))

    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()
    await wrapper.find('[aria-controls="td-order-account-filter"]').trigger('click')
    const boxes = wrapper.findAll('[data-test="td-account-filter"] input[type="checkbox"]')
    await boxes.find(box => box.attributes('title') === 'acc_b')!.setValue(false)
    await flushPromises()

    await wrapper.find('[data-test="td-batch-cancel"]').trigger('click')
    await flushPromises()

    const error = wrapper.find('[data-test="td-batch-cancel-error"]')
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('未确认')
    expect(error.text()).not.toContain('失败')
    expect(wrapper.find('[data-test="td-batch-cancel-result"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('批量撤单客户端超时（ApiTimeoutError，无 status）也说「未确认」而非失败', async () => {
    // 契约 rest §1：写端点超时的语义是**结果不明**，不得说成「失败」，也不得自动重试。
    vi.mocked(tdApi.getOrders).mockResolvedValue(listResponse([row({ order_id: 42 })]))
    vi.mocked(tdApi.batchCancel).mockRejectedValue(new ApiTimeoutError(10_000))

    const wrapper = mount(OrdersTab, { props: LIST_PROPS })
    await flushPromises()
    await wrapper.find('[aria-controls="td-order-account-filter"]').trigger('click')
    const boxes = wrapper.findAll('[data-test="td-account-filter"] input[type="checkbox"]')
    await boxes.find(box => box.attributes('title') === 'acc_b')!.setValue(false)
    await flushPromises()

    await wrapper.find('[data-test="td-batch-cancel"]').trigger('click')
    await flushPromises()

    const error = wrapper.find('[data-test="td-batch-cancel-error"]')
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('未确认')
    expect(error.text()).not.toContain('失败')
    wrapper.unmount()
  })

  // ===== WS 隔离（#737 AC：委托/成交 tab 不再注册/消费 WS）=====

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
})
