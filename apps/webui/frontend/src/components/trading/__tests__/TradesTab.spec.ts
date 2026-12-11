import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { nextTick } from 'vue'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import TradesTab from '../TradesTab.vue'
import {
  TD_BATCH_INTERVAL_MS,
  __resetTdBatchSchedulerForTests,
  useTdTradesStore,
} from '@/stores/tdTrades'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { useToastStore } from '@/stores/toast'
import { installClipboardStub, restoreClipboard } from '@/test-utils/clipboard'
import { installDownloadStub, readCsvBlob } from './exportTestHelpers'
import type { DownloadStub } from './exportTestHelpers'
import { tdApi } from '@/api/td'
import type { TdHistoryAccountEntry } from '@/api/td'
import type { TdTradeRow } from '@/types/api'

vi.mock('@/api/td', () => ({
  tdApi: { getOrders: vi.fn(), getTrades: vi.fn() },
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

describe('TradesTab 历史直查渲染与交互（#737，契约 rest §2.9）', () => {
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
    for (const label of ['时间', '账户', '合约', '方向', '开平', '成交价', '成交量', '委托号', '策略']) {
      expect(header).toContain(label)
    }

    const text = wrapper.text()
    expect(text).toContain('交易日 2026-10-09')
    expect(text).toContain('09:00:05')  // 32405s
    expect(text).toContain('acc_a')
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
    // 列宽类仍在（否则该列不参与 flex 定宽，后面所有列错位）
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

  it('账户列与筛选面板显示 account_name，id 保留在 title；过滤参数仍是 id（ADR 0056/#470 AC3）', async () => {
    useTdAccountsStore().applyTdConfig('dztd_ctp', {
      qry_min_interval_ms: 1100,
      accounts: [{ account_id: 'acc_a', account_name: '主账户', enabled: true, ext: { broker_id: '9999', password: '****' } }],
      ext: {},
    })
    vi.mocked(tdApi.getTrades).mockResolvedValue(listResponse([trade()]))
    const wrapper = mount(TradesTab, { props: LIST_PROPS })
    await flushPromises()

    const accountCell = wrapper.find('.stub-row .td-trade__col--account')
    expect(accountCell.text()).toBe('主账户')
    expect(accountCell.attributes('title')).toBe('acc_a')

    await wrapper.find('[aria-controls="td-trade-account-filter"]').trigger('click')
    const labels = wrapper.findAll('.td-trades__filter-label').map(node => node.text())
    expect(labels).toContain('主账户')
    expect(labels).toContain('acc_b')
    const boxes = wrapper.findAll('[data-test="td-trade-account-filter"] input[type="checkbox"]')
    expect(boxes[0].attributes('aria-label')).toBe('筛选账户 主账户')
    expect(boxes[0].attributes('title')).toBe('acc_a')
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
    expect(wrapper.text()).toContain('交易日 2026-10-08')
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

    expect(wrapper.find('[role="dialog"]').exists()).toBe(false)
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

    it('导出 CSV：按游标拉全量（limit=1000，不是只导已加载页），文件名/中文表头/全部行齐备', async () => {
      // FileReader 在假定时器下不可靠：本用例用真实定时器
      vi.useRealTimers()
      const download = stubDownload()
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
      // 列 = 页面可见列，表头 = 页面中文标签；3 行数据（跨两页）
      expect(csv).toContain('时间,账户,合约,方向,开平,成交价,成交量,委托号,策略')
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
      expect(text.split('\r\n')[0]).toBe('时间\t账户\t合约\t方向\t开平\t成交价\t成交量\t委托号\t策略')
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
  })
})
