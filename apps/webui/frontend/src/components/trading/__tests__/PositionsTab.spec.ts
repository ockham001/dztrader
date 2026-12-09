import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import PositionsTab from '../PositionsTab.vue'
import { tdApi } from '@/api/td'
import type { TdHistoryAccountEntry } from '@/api/td'
import type { TdPositionRow } from '@/types/api'

vi.mock('@/api/td', () => ({
  tdApi: { getPositions: vi.fn() },
}))

// 虚拟滚动容器：真实 RecycleScroller 依赖 DOM 尺寸/虚拟化计算，测试以「全量渲染」的 stub
// 替代（口径同 OrdersTab.spec.ts）。历史持仓基线一次拉全，组件不消费 update 事件。
vi.mock('vue-virtual-scroller', () => ({
  RecycleScroller: {
    name: 'RecycleScroller',
    props: {
      items: { type: Array, default: () => [] },
      itemSize: { type: Number, default: 36 },
      keyField: { type: [String, Function], default: '' },
    },
    setup(_props: unknown, { expose }: { expose: (api: Record<string, unknown>) => void }) {
      expose({ scrollToItem: vi.fn() })
    },
    template: `
      <div class="stub-scroller">
        <div
          v-for="(item, index) in items"
          :key="index"
          class="stub-row"
          :data-position-key="item.account_id + '|' + item.instrument_id + '|' + item.direction"
        >
          <slot :item="item" :index="index" />
        </div>
      </div>`,
  },
}))

/** 选中交易日（历史直查作用域） */
const SELECTED_DAY = '20261009'

function meta(overrides: Partial<TdHistoryAccountEntry> = {}): TdHistoryAccountEntry {
  return { account_id: 'acc_a', account_name: '', deleted: false, ...overrides }
}

/** 页面下发的最小 props（与 TradingDataView 实际传入同形，#737/#738） */
function props(overrides: Record<string, unknown> = {}) {
  return {
    date: SELECTED_DAY,
    accountOptions: ['acc_a', 'acc_b'],
    accountMeta: [meta(), meta({ account_id: 'acc_b', account_name: '乙账户' })],
    ...overrides,
  }
}

function position(overrides: Partial<TdPositionRow> = {}): TdPositionRow {
  return {
    account_id: 'acc_a',
    date: SELECTED_DAY,
    instrument_id: 'rb2601',
    exchange_id: 'SHFE',
    direction: 'Long',
    volume: 5,
    frozen_volume: 1,
    today_volume: 2,
    yd_volume: 3,
    price: 3512.5,
    price_decimals: 1,
    seq: 7,
    ...overrides,
  }
}

function listResponse(items: TdPositionRow[], overrides: Record<string, unknown> = {}) {
  return {
    available: true as const,
    trading_day: SELECTED_DAY,
    online_accounts: ['acc_a'],
    items,
    next_cursor: null,
    ...overrides,
  }
}

const LIST_PROPS = props()

describe('PositionsTab 历史直查渲染与交互（#738，契约 rest §2.9）', () => {
  beforeEach(() => {
    vi.useFakeTimers()
    vi.resetAllMocks()
  })
  afterEach(() => {
    vi.useRealTimers()
  })

  it('挂载时按历史作用域（date + 历史账户集）拉持仓并渲染 (account, instrument, direction) 行', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue(listResponse([
      position(),
      position({
        account_id: 'acc_b',
        instrument_id: 'ag2601',
        direction: 'Short',
        volume: 1,
        today_volume: 1,
        yd_volume: 0,
        frozen_volume: 0,
        price: 3500,
        price_decimals: 2,
        seq: 8,
      }),
    ]))
    const wrapper = mount(PositionsTab, { props: LIST_PROPS })
    await flushPromises()

    // 历史直查：请求带 date（作用域），不带 accounts = 该交易日全部账户
    expect(tdApi.getPositions).toHaveBeenCalledWith({
      limit: 200,
      date: SELECTED_DAY,
      accounts: undefined,
    })
    expect(wrapper.findAll('.stub-row')).toHaveLength(2)
    const text = wrapper.text()
    expect(text).toContain('交易日 2026-10-09')

    // 一行一条 (account, instrument, direction)：不按合约分组/轧差
    const directions = wrapper.findAll('.stub-row .td-position__col--direction').map(cell => cell.text())
    expect(directions).toEqual(['多', '空'])
    // 展示名来自 accountMeta（account_name 空则回落 account_id）
    const accounts = wrapper.findAll('.stub-row .td-position__col--account').map(cell => cell.text())
    expect(accounts).toEqual(['acc_a', '乙账户'])
    // 价格按行内 price_decimals（契约 webui-ws §5 第 12 条，禁止自行推断小数位）
    const prices = wrapper.findAll('.stub-row .td-position__col--price').map(cell => cell.text())
    expect(prices).toEqual(['3512.5', '3500.00'])
    // 今仓/昨仓直接展示行内字段（总持仓 / 今仓 / 昨仓 / 冻结）
    const volumes = wrapper.findAll('.stub-row').map(row => (
      row.findAll('.td-position__col--volume').map(cell => cell.text())
    ))
    expect(volumes[0]).toEqual(['5', '2', '3', '1'])
    expect(volumes[1]).toEqual(['1', '1', '0', '0'])
    wrapper.unmount()
  })

  it('账户筛选：取消一个账户后按 accounts + date 重拉（选项来自历史账户集）', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue(listResponse([position()]))
    const wrapper = mount(PositionsTab, { props: LIST_PROPS })
    await flushPromises()

    await wrapper.find('[aria-controls="td-position-account-filter"]').trigger('click')
    const boxes = wrapper.findAll('[data-test="td-position-account-filter"] input[type="checkbox"]')
    expect(boxes).toHaveLength(2)
    expect(boxes.every(box => (box.element as HTMLInputElement).checked)).toBe(true)

    await boxes[1].trigger('change')
    await flushPromises()

    expect(tdApi.getPositions).toHaveBeenLastCalledWith({
      limit: 200,
      date: SELECTED_DAY,
      accounts: ['acc_a'],
    })
    expect(wrapper.text()).toContain('账户 1/2')
    wrapper.unmount()
  })

  it('降级响应（available:false）展示统一降级提示条，不显示空态冒充「无持仓」', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue({ available: false, reason: 'not_found' })
    const wrapper = mount(PositionsTab, { props: LIST_PROPS })
    await flushPromises()

    const banner = wrapper.find('[data-test="td-degraded-banner"]')
    expect(banner.exists()).toBe(true)
    expect(banner.text()).toContain('交易数据暂不可用')
    expect(banner.text()).toContain('交易库尚未建立')
    expect(wrapper.findAll('.stub-row')).toHaveLength(0)
    expect(wrapper.find('[data-test="td-positions-empty"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('切换交易日（props.date 变化）→ 新作用域从首页重拉，旧行不残留', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValueOnce(listResponse([position()]))
    const wrapper = mount(PositionsTab, { props: LIST_PROPS })
    await flushPromises()
    expect(wrapper.findAll('.stub-row')).toHaveLength(1)

    vi.mocked(tdApi.getPositions).mockResolvedValueOnce(
      listResponse([position({ date: '20261008', account_id: 'acc_b', direction: 'Short' })]))
    await wrapper.setProps({ date: '20261008' })
    await flushPromises()

    expect(tdApi.getPositions).toHaveBeenLastCalledWith({
      limit: 200,
      date: '20261008',
      accounts: undefined,
    })
    expect(wrapper.text()).toContain('交易日 2026-10-08')
    expect(wrapper.findAll('.stub-row')).toHaveLength(1)
    expect(wrapper.find('.stub-row .td-position__col--account').text()).toBe('乙账户')
    wrapper.unmount()
  })

  it('跟随 next_cursor 拉完整基线：两页都并入（页拼接不丢行），展示保持服务端升序', async () => {
    // 第 2 页 key 必须**大于**第 1 页最后的 key（契约 rest §2.9.2 游标口径 =
    // (account_id, instrument_id, direction) 升序），否则断言证明的是本地重排而不是页拼接
    vi.mocked(tdApi.getPositions)
      .mockResolvedValueOnce(
        listResponse([position({ instrument_id: 'rb2601' })], { next_cursor: 'c1' }))
      .mockResolvedValueOnce(listResponse([position({ instrument_id: 'rb2610', seq: 9 })]))
    const wrapper = mount(PositionsTab, { props: LIST_PROPS })
    await flushPromises()

    expect(tdApi.getPositions).toHaveBeenCalledTimes(2)
    expect(tdApi.getPositions).toHaveBeenLastCalledWith({
      limit: 200,
      cursor: 'c1',
      date: SELECTED_DAY,
      accounts: undefined,
    })
    // (a) 页拼接完整：两页的行都在（缺一页 = 少持仓）
    const instruments = wrapper.findAll('.stub-row .td-position__col--instrument').map(cell => cell.text())
    expect(instruments).toEqual(['rb2601', 'rb2610'])
    wrapper.unmount()
  })

  it('本地合并：同业务键重复行按 seq 大者胜（防御服务端分页重叠/重复行）', async () => {
    // 历史端点按契约不该返回重复业务键；这里构造同键不同 seq 的两行，证明合并不静默产生双行
    // 也不是先到者胜——与列表工厂「同键 seq 大者胜」同一口径。
    vi.mocked(tdApi.getPositions).mockResolvedValue(listResponse([
      position({ volume: 5, seq: 3 }),
      position({ volume: 7, seq: 5 }),
    ]))
    const wrapper = mount(PositionsTab, { props: LIST_PROPS })
    await flushPromises()

    // (b) 去重：同 (account, instrument, direction) 只保留一行，且取 seq 更大的版本
    expect(wrapper.findAll('.stub-row')).toHaveLength(1)
    expect(wrapper.find('.stub-row .td-position__col--volume').text()).toBe('7')
    wrapper.unmount()
  })
})
