import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { nextTick } from 'vue'
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import { DOMWrapper, mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import PositionsTab from '../PositionsTab.vue'
import OrdersTab from '../OrdersTab.vue'
import TradesTab from '../TradesTab.vue'
import FundsTab from '../FundsTab.vue'
import { COLUMN_WIDTHS_STORAGE_KEY } from '@/composables/dataBrowserColumnWidths'
import {
  TABLE_COLUMN_STATE_STORAGE_KEY,
  TABLE_COLUMN_STATE_VERSION,
} from '@/composables/useTableColumnState'
import { useToastStore } from '@/stores/toast'
import { installClipboardStub, restoreClipboard } from '@/test-utils/clipboard'
import { installDownloadStub, readCsvBlob } from './exportTestHelpers'
import type { DownloadStub } from './exportTestHelpers'
import { createStyleRuleBody } from './styleRuleBody'
import { installViewport } from '@/test-utils/viewportStub'
import { tdApi } from '@/api/td'
import type { TdHistoryAccountEntry } from '@/api/td'
import { userPreferencesApi } from '@/api/preferences'
import { useAuthStore } from '@/stores/auth'
import type { TdOrderRow, TdPositionRow, TdTradingAccountRow } from '@/types/api'

vi.mock('@/api/td', () => ({
  tdApi: {
    getPositions: vi.fn(),
    getOrders: vi.fn(),
    // 跨表隔离用例要同时挂载成交 / 资金两张表（四表互不干扰是 #858 的 AC）
    getTrades: vi.fn(),
    getTradingAccounts: vi.fn(),
  },
}))

// #1369：行排序只存本机（不写远端偏好）；登录用户下列状态同步适配器会订阅偏好端点，
// 这里顶掉它，避免用例触发真实 fetch（行排序用例不关心列状态远端同步）。
vi.mock('@/api/preferences', () => ({
  userPreferencesApi: { get: vi.fn(), put: vi.fn() },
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

// #1369：行排序本地存储键的字面值（独立于实现常量做 oracle）
const ROW_SORT_STORAGE_KEY = 'dztrader:table-row-sort:v1'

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
    open_price: 3510.0,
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

/** 挂载并等首屏两行数据就绪（列宽 / 列定制两个 describe 共用） */
async function mountLoaded(): Promise<ReturnType<typeof mount>> {
  vi.mocked(tdApi.getPositions).mockResolvedValue(listResponse([
    position(),
    position({ instrument_id: 'ag2601', direction: 'Short', seq: 8 }),
  ]))
  const wrapper = mount(PositionsTab, { props: LIST_PROPS })
  await flushPromises()
  return wrapper
}

/** 表头当前的生效顺序（用列宽手柄的 data-test 读出列 key，与面板行顺序可比） */
function positionsHeaderKeys(wrapper: ReturnType<typeof mount>): string[] {
  return wrapper.findAll('.td-positions__header [data-test^="td-positions-resize-"]')
    .map(handle => (handle.attributes('data-test') ?? '').replace('td-positions-resize-', ''))
}

/** 表头单元格的 flex order（视觉顺序） */
function positionsHeaderOrders(wrapper: ReturnType<typeof mount>): string[] {
  return wrapper.findAll('.td-positions__header .td-position__col--head')
    .map(cell => (cell.element as HTMLElement).style.order)
}

/** 面板行当前的顺序（含隐藏列） */
function positionsDialogKeys(): string[] {
  return bodyDom().findAll('[data-test^="td-column-row-"]')
    .map(rowEl => (rowEl.attributes('data-test') ?? '').replace('td-column-row-', ''))
}

/** 数据行单元格的 flex order（数据行逐列硬编码，靠 order 表达顺序；不含行选择列） */
function positionRowCellOrders(wrapper: ReturnType<typeof mount>): string[] {
  return wrapper.find('.stub-row .td-position')
    .findAll('.td-position__col')
    .filter(cell => !cell.classes().includes('td-position__col--select'))
    .map(cell => (cell.element as HTMLElement).style.order)
}

/** 持仓表在列状态存储里的那一条（未写过 = undefined） */
function storedPositionsState(): Record<string, unknown> | undefined {
  return JSON.parse(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}')['trading-data:positions']
}

/** 委托行（跨表隔离用例只需要一行能渲染的数据） */
function orderRow(overrides: Partial<TdOrderRow> = {}): TdOrderRow {
  const orderId = overrides.order_id ?? 1
  return {
    account_id: 'acc_a',
    date: SELECTED_DAY,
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

function orderListResponse(items: TdOrderRow[], overrides: Record<string, unknown> = {}) {
  return {
    available: true as const,
    trading_day: SELECTED_DAY,
    online_accounts: ['acc_a'],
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

describe('PositionsTab 历史直查渲染与交互（#738，契约 rest §2.9）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.useFakeTimers()
    vi.resetAllMocks()
    installViewport(1024)
  })
  afterEach(() => {
    vi.useRealTimers()
    vi.unstubAllGlobals()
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
        open_price: 3499.5,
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
    // #793：顶部「交易日 xxx · 显示 N 条」文字行已删除，日期改为表格首列
    expect(wrapper.find('.td-positions__meta').exists()).toBe(false)
    expect(wrapper.text()).not.toContain('交易日 2026-10-09')
    // 首行日期列：行内 date（YYYYMMDD）展示为 YYYY-MM-DD
    expect(wrapper.find('.stub-row .td-position__col--date').text()).toBe('2026-10-09')

    // 一行一条 (account, instrument, direction)：不按合约分组/轧差
    const directions = wrapper.findAll('.stub-row .td-position__col--direction').map(cell => cell.text())
    expect(directions).toEqual(['多', '空'])
    // #792：方向色语义与仪表盘一致——多（Long）= trade-buy（涨色红）、空（Short）= trade-sell（跌色绿）
    const directionCells = wrapper.findAll('.stub-row .td-position__col--direction')
    expect(directionCells[0]!.classes()).toContain('trade-buy')
    expect(directionCells[0]!.classes()).not.toContain('trade-sell')
    expect(directionCells[1]!.classes()).toContain('trade-sell')
    expect(directionCells[1]!.classes()).not.toContain('trade-buy')
    // 展示名来自 accountMeta（account_name 空则回落 account_id）
    const accounts = wrapper.findAll('.stub-row .td-position__col--account').map(cell => cell.text())
    expect(accounts).toEqual(['acc_a', '乙账户'])
    // #848：账户拆两列——名称列（上）之外，ID 列展示行内 account_id 原值（可复制）
    const accountIds = wrapper.findAll('.stub-row .td-position__col--account-id').map(cell => cell.text())
    expect(accountIds).toEqual(['acc_a', 'acc_b'])
    // 开仓均价与持仓均价分别按各自数值、共用行内 price_decimals（契约 webui-ws §5 第 12 条，禁止自行推断小数位）
    const headers = wrapper.findAll('.td-positions__header .td-position__col--head')
      .map(cell => cell.text())
    expect(headers).toContain('开仓均价')
    expect(headers).toContain('持仓均价')
    const prices = wrapper.findAll('.stub-row .td-position__col--price').map(cell => cell.text())
    expect(prices).toEqual(['3510.0', '3512.5', '3499.50', '3500.00'])
    // 今仓/昨仓直接展示行内字段（总持仓 / 今仓 / 昨仓 / 冻结）
    const volumes = wrapper.findAll('.stub-row').map(row => (
      row.findAll('.td-position__col--volume').map(cell => cell.text())
    ))
    expect(volumes[0]).toEqual(['5', '2', '3', '1'])
    expect(volumes[1]).toEqual(['1', '1', '0', '0'])
    wrapper.unmount()
  })

  it('方向色语义与仪表盘一致（#792）：净 / 未知不染买卖色（中性）', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue(listResponse([
      position({ direction: 'Net', instrument_id: 'cu2601', seq: 9 }),
      position({ direction: 'Unknown', instrument_id: 'al2601', seq: 10 }),
    ]))
    const wrapper = mount(PositionsTab, { props: LIST_PROPS })
    await flushPromises()

    /** 按方向文案取方向单元格（行序由服务端 (account, instrument, direction) 升序决定） */
    const cell = (text: string) =>
      wrapper.findAll('.stub-row .td-position__col--direction').find(node => node.text() === text)!

    for (const text of ['净', '未知']) {
      const neutral = cell(text)
      expect(neutral.classes()).not.toContain('trade-buy')
      expect(neutral.classes()).not.toContain('trade-sell')
    }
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

  it('账户选项集为空：不传 accounts、文案为「账户 0」且不出现空态误导', async () => {
    // #750：适配器 getter 走 `tdListEffectiveAccounts` 的空选项分支（返回 []）——
    // 该分支此前只有纯函数级用例，没有组件级观测点：全选判定必须为 true（不传 accounts）
    vi.mocked(tdApi.getPositions).mockResolvedValue(listResponse([]))
    const wrapper = mount(PositionsTab, {
      props: props({ accountOptions: [], accountMeta: [] }),
    })
    await flushPromises()

    expect(tdApi.getPositions).toHaveBeenCalledWith({
      limit: 200,
      date: SELECTED_DAY,
      accounts: undefined,
    })
    expect(wrapper.text()).toContain('账户 0')
    expect(wrapper.text()).not.toContain('全部账户（0）')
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
    // #793：顶部「交易日 xxx · 显示 N 条」文字行已删除，日期改为表格首列
    expect(wrapper.find('.td-positions__meta').exists()).toBe(false)
    expect(wrapper.text()).not.toContain('交易日 2026-10-08')
    expect(wrapper.findAll('.stub-row')).toHaveLength(1)
    expect(wrapper.find('.stub-row .td-position__col--account').text()).toBe('乙账户')
    expect(wrapper.find('.stub-row .td-position__col--account-id').text()).toBe('acc_b')
    wrapper.unmount()
  })

  it('账户名称单元格复用共享详情入口（#889：其余三表与委托表同一实现）', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue(listResponse([position()]))
    const wrapper = mount(PositionsTab, { props: LIST_PROPS })
    await flushPromises()

    const nameCell = wrapper.get('.stub-row .td-position__col--account')
    expect(nameCell.element.tagName).toBe('BUTTON')
    expect(nameCell.attributes('aria-label')).toBe('查看账户 acc_a 的账户 ID')
    await nameCell.trigger('click')
    expect(bodyDom().get('[data-test="td-account-detail-name"]').text()).toBe('acc_a')
    expect(bodyDom().get('[data-test="td-account-detail-id"]').text()).toBe('acc_a')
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
      vi.mocked(tdApi.getPositions).mockImplementation(async (query = {}) => {
        if (query.limit !== 1000) return listResponse([position()])
        if (query.cursor === undefined) {
          return listResponse(
            [position(), position({ instrument_id: 'ag2601', direction: 'Short', seq: 8 })],
            { next_cursor: 'c1' },
          )
        }
        // 跨页：第二页换一个账户，钉住导出里「账户名称」「账户 ID」两列各自取到对应的值
        return listResponse([position({ account_id: 'acc_b', instrument_id: 'rb2610', seq: 9 })])
      })
      const wrapper = mount(PositionsTab, { props: LIST_PROPS })
      await flushPromises()
      await wrapper.find('[data-test="td-export-start"]').trigger('click')
      await flushPromises()

      const exportQueries = vi.mocked(tdApi.getPositions).mock.calls
        .map(call => call[0])
        .filter(query => query?.limit === 1000)
      expect(exportQueries).toEqual([
        { limit: 1000, date: SELECTED_DAY, accounts: undefined },
        { limit: 1000, cursor: 'c1', date: SELECTED_DAY, accounts: undefined },
      ])
      expect(download.blobs).toHaveLength(1)
      expect(download.filename()).toMatch(/^持仓-20261009-\d{8}-\d{6}\.csv$/)
      const csv = await readCsvBlob(download.blobs[0]!)
      // 列 = 页面可见列，表头 = 页面中文标签；3 行数据（跨两页）
      expect(csv).toContain('日期,账户名称,账户 ID,合约,交易所,方向,总持仓,今仓,昨仓,冻结,开仓均价,持仓均价')
      // #848：两列相邻且名称在前（导出顺序 = 表格列顺序）
      expect(csv).toContain('账户名称,账户 ID')
      // #848：名称为空回落 id（acc_a），有名字则取 accountMeta.account_name（乙账户）——ID 列是行内原值
      expect(csv).toContain('acc_a,acc_a')
      expect(csv).toContain('乙账户,acc_b')
      // #793：导出列由表格列数组派生——CSV 表头必须逐列等于页面表头标签（缺键在 setup 期抛错）。
      // 比原来强在哪：#848 起已有「CSV 首行 = DOM 表头逐字」的 toEqual（模板行与导出映射漂移
      // 能红），但列数没被钉住；现在再加 toHaveLength(12) 与全列断言——列被漏进 / 漏出导出、
      // 或某列只在导出里出现一次，都会红（导出恒为全列，契约 rest §4）。
      const domLabels = wrapper.findAll('.td-positions__header .td-position__col--head')
        .map(cell => cell.text())
      const csvLabels = csv.replace(/^\uFEFF/, '').split('\r\n')[0]!.split(',')
      expect(csvLabels).toEqual(domLabels)
      expect(csvLabels).toHaveLength(12)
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
      vi.mocked(tdApi.getPositions).mockImplementation(async (query = {}) => {
        if (query.limit === 1000) return listResponse([position({ account_id: 'acc_b' })])
        return listResponse([position()])
      })
      const wrapper = mount(PositionsTab, { props: LIST_PROPS })
      await flushPromises()
      // 取消勾选 acc_a → 生效筛选只剩 acc_b
      await wrapper.find('[aria-controls="td-position-account-filter"]').trigger('click')
      const boxes = wrapper.findAll('[data-test="td-position-account-filter"] input[type="checkbox"]')
      await boxes[0]!.trigger('change')
      await flushPromises()

      await wrapper.find('[data-test="td-export-start"]').trigger('click')
      await flushPromises()
      expect(vi.mocked(tdApi.getPositions)).toHaveBeenLastCalledWith({
        limit: 1000,
        date: SELECTED_DAY,
        accounts: ['acc_b'],
      })
      wrapper.unmount()
    })

    it('导出一页后显示「已拉 N 行」进度，取消则不生成文件（且不报成功）', async () => {
      const download = stubDownload()
      let resolveSecond: ((value: Awaited<ReturnType<typeof tdApi.getPositions>>) => void) | null = null
      vi.mocked(tdApi.getPositions).mockImplementation(async (query = {}) => {
        if (query.limit !== 1000) return listResponse([position()])
        if (query.cursor === undefined) {
          return listResponse([position()], { next_cursor: 'c1' })
        }
        return new Promise(resolve => { resolveSecond = resolve })
      })
      const wrapper = mount(PositionsTab, { props: LIST_PROPS })
      await flushPromises()
      await wrapper.find('[data-test="td-export-start"]').trigger('click')
      await flushPromises()

      const progress = wrapper.get('[data-test="td-export-progress"]')
      expect(progress.text()).toContain('已拉 1 行')
      expect(wrapper.find('[data-test="td-export-start"]').exists()).toBe(false)

      await wrapper.find('[data-test="td-export-cancel"]').trigger('click')
      resolveSecond!(listResponse([position({ instrument_id: 'ag2601', seq: 8 })]))
      await flushPromises()

      expect(download.blobs).toHaveLength(0)
      expect(wrapper.find('[data-test="td-export-progress"]').exists()).toBe(false)
      expect(wrapper.find('[data-test="td-export-error"]').exists()).toBe(false)
      expect(wrapper.get('[data-test="td-export-result"]').text())
        .toBe('已取消导出（已拉 2 行，未生成文件）')
      wrapper.unmount()
    })

    it('导出失败可见且文案不说成成功（降级与网络失败两条路径）', async () => {
      vi.mocked(tdApi.getPositions).mockImplementation(async (query = {}) => {
        if (query.limit === 1000) return { available: false, reason: 'busy' }
        return listResponse([position()])
      })
      const wrapper = mount(PositionsTab, { props: LIST_PROPS })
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
      vi.mocked(tdApi.getPositions).mockImplementation(async (query = {}) => {
        if (query.limit === 1000) throw new Error('网络错误')
        return listResponse([position()])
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
      vi.mocked(tdApi.getPositions).mockResolvedValue(listResponse([
        position(),
        position({ instrument_id: 'ag2601', direction: 'Short', seq: 8 }),
      ]))
      const wrapper = mount(PositionsTab, { props: LIST_PROPS })
      await flushPromises()

      const copyButton = () => wrapper.get('[data-test="td-copy-selected"]')
      expect(copyButton().attributes('disabled')).toBeDefined()
      const boxes = wrapper.findAll('[data-test="td-position-select"]')
      expect(boxes).toHaveLength(2)

      await boxes[0]!.trigger('change')
      expect(copyButton().attributes('disabled')).toBeUndefined()
      expect(copyButton().text()).toContain('1')
      await copyButton().trigger('click')
      await flushPromises()

      expect(writeText).toHaveBeenCalledTimes(1)
      const text = writeText.mock.calls[0]![0] as string
      expect(text.split('\r\n')[0]).toBe('日期\t账户名称\t账户 ID\t合约\t交易所\t方向\t总持仓\t今仓\t昨仓\t冻结\t开仓均价\t持仓均价')
      // 列表按服务端 (account, instrument, direction) 升序：首行是 ag2601（勾选的就是它）
      expect(text.split('\r\n')[1]).toContain('ag2601')
      expect(text.split('\r\n')).toHaveLength(2)
      expect(wrapper.get('[data-test="td-export-result"]').text()).toBe('已复制 1 行')
      wrapper.unmount()
    })

    it('表头复选框全选已加载行 / 再点取消全选', async () => {
      vi.mocked(tdApi.getPositions).mockResolvedValue(listResponse([
        position(),
        position({ instrument_id: 'ag2601', direction: 'Short', seq: 8 }),
      ]))
      const wrapper = mount(PositionsTab, { props: LIST_PROPS })
      await flushPromises()
      const selectAll = () => wrapper.get('[data-test="td-positions-select-all"]')
      const checkedCount = () => wrapper
        .findAll('[data-test="td-position-select"]')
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

// ===== #793 列宽与横向滚动（结构：scroll 容器 → grid(max-content) → header + body）=====

/** PositionsTab.vue 源码：scoped style 在 jsdom 里不注入，样式只做规则文本断言（同 DataView.spec） */
const positionsSource = readFileSync(
  join(dirname(fileURLToPath(import.meta.url)), '..', 'PositionsTab.vue'),
  'utf8',
)

/** 取 PositionsTab.vue scoped style 里某选择器的规则体（选择器按整行字面量匹配） */
const styleRuleBody = createStyleRuleBody(positionsSource, 'PositionsTab.vue')

describe('PositionsTab 列宽与横向滚动（#793）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    localStorage.clear()
    installViewport(1024)
  })
  afterEach(() => {
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  it('表头与数据行在同一个横向滚动容器内，x 轴由容器承担', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue(listResponse([position()]))
    const wrapper = mount(PositionsTab, { props: LIST_PROPS })
    await flushPromises()

    // 表头与首行同属 [data-test="td-positions-grid-scroll"]：横滚时两处一起移动（列始终对齐）
    const scroll = wrapper.find('[data-test="td-positions-grid-scroll"]')
    expect(scroll.exists()).toBe(true)
    expect(scroll.find('.td-positions__header').exists()).toBe(true)
    expect(scroll.find('.td-positions__body .stub-row').exists()).toBe(true)

    // x 轴滚动归容器、y 轴仍归内部虚拟滚动（jsdom 无布局，只断言规则文本）
    const rule = styleRuleBody('.td-positions__scroll')
    expect(rule).toContain('overflow-x: auto')
    expect(rule).toContain('overflow-y: hidden')
    // 内容宽度由 max-content 决定：列宽显式 px 撑出横滚
    expect(styleRuleBody('.td-positions__grid')).toContain('width: max-content')
    wrapper.unmount()
  })

  it('每列有显式 px 宽度：表头与首行数据行逐列同宽', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue(listResponse([position()]))
    const wrapper = mount(PositionsTab, { props: LIST_PROPS })
    await flushPromises()

    const headerWidths = wrapper.findAll('.td-positions__header .td-position__col--head')
      .map(cell => (cell.element as HTMLElement).style.width)
    // 12 列（#848 账户拆两列；日期为首列；持仓行新增开仓均价列）：宽度是显式 px，不是 flex 分配 / auto 布局
    expect(headerWidths).toHaveLength(12)
    for (const width of headerWidths) expect(width).toMatch(/^\d+px$/)

    // 首行数据行逐列同宽（选择列只有 flex 固定宽、没有行内 width，按空 width 过滤）
    const rowWidths = wrapper.find('.stub-row .td-position').findAll('.td-position__col')
      .filter(cell => (cell.element as HTMLElement).style.width !== '')
      .map(cell => (cell.element as HTMLElement).style.width)
    expect(rowWidths).toEqual(headerWidths)
    wrapper.unmount()
  })

  it('窄屏（<768）与宽屏一致渲染账户 ID 列（不再声明 hiddenBelow）；导出恒全列（见导出用例）', async () => {
    // 宽屏（1024）
    const wide = await mountLoaded()
    expect(wide.find('.td-positions__header .td-position__col--account-id').exists()).toBe(true)
    const wideCell = wide.find('.stub-row .td-position__col--account-id').element as HTMLElement
    expect(wideCell.style.display).not.toBe('none')
    const wideKeys = positionsHeaderKeys(wide)
    expect(wideKeys).toHaveLength(12)
    wide.unmount()

    // 窄屏（500）：#1233 起五表账户 ID 列不再声明 hiddenBelow，任何宽度都渲染账户名称 + 账户 ID 两列，
    // 表头列数 / 顺序与宽屏一致
    installViewport(500)
    const narrow = await mountLoaded()
    expect(narrow.find('.td-positions__header .td-position__col--account-id').exists()).toBe(true)
    expect(narrow.find('.td-positions__header .td-position__col--account').exists()).toBe(true)
    const idCell = narrow.find('.stub-row .td-position__col--account-id')
      .element as HTMLElement
    expect(idCell.textContent).toBe('acc_a')
    expect(idCell.style.display).not.toBe('none')
    const nameCell = narrow.find('.stub-row .td-position__col--account').element as HTMLElement
    expect(nameCell.style.display).not.toBe('none')
    // 表头列数与顺序和宽屏完全一致（账户名称、账户 ID 都在）
    expect(positionsHeaderKeys(narrow)).toEqual(wideKeys)
    expect(positionsHeaderKeys(narrow)).toContain('account')
    expect(positionsHeaderKeys(narrow)).toContain('accountId')
    narrow.unmount()
  })

  it('拖拽表头右边界改宽：松手后按「页面标识 + 列 key」写入 localStorage，重挂载后保持', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue(listResponse([position()]))
    const wrapper = mount(PositionsTab, { props: LIST_PROPS })
    await flushPromises()

    const headerCell = () => wrapper.find('.td-positions__header .td-position__col--head')
    const headerWidth = () => Number.parseFloat((headerCell().element as HTMLElement).style.width)
    const startWidth = headerWidth()
    expect(Number.isFinite(startWidth)).toBe(true)

    // 按下首列（日期列）右边界手柄，拖动 60px
    const resizer = wrapper.find('[data-test="td-positions-resize-date"]')
    expect(resizer.exists()).toBe(true)
    resizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 160 }))
    await nextTick()
    // 拖动中实时生效；松手才落盘
    expect(headerWidth()).toBe(startWidth + 60)
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBeNull()
    expect(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY)).toBeNull()

    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(headerWidth()).toBe(startWidth + 60)
    // 比原来强在哪：原来只断言旧列宽键里恰好有一条宽度，分不清新的状态对象是否被写坏；
    // 现在断言**同一个**列状态对象（同一版本号）里的 widths，并且 order / visible 必须各自
    // 仍是完整 12 列——宽度与顺序 / 显隐同一次读写。页面标识 = trading-data:positions，key = date。
    expect(storedPositionsState()).toMatchObject({
      version: TABLE_COLUMN_STATE_VERSION,
      widths: { date: startWidth + 60 },
    })
    expect(storedPositionsState()!.order).toHaveLength(12)
    expect(storedPositionsState()!.visible).toHaveLength(12)
    // 旧列宽键仍为 null（宽度只进新键，两套持久化不并存）
    expect(localStorage.getItem(COLUMN_WIDTHS_STORAGE_KEY)).toBeNull()

    // 卸载解除 window 拖拽监听；重挂载（页面刷新等价）后宽度仍取自 localStorage
    wrapper.unmount()
    const refreshed = mount(PositionsTab, { props: LIST_PROPS })
    await flushPromises()
    const refreshedHeader = () => refreshed.find('.td-positions__header .td-position__col--head')
    const refreshedWidth = () => Number.parseFloat(
      (refreshedHeader().element as HTMLElement).style.width,
    )
    expect(refreshedWidth()).toBe(startWidth + 60)

    // 键盘 ArrowRight 微调 +16 并持久化（拖拽的无障碍等价入口）
    await refreshed.find('[data-test="td-positions-resize-date"]').trigger('keydown', { key: 'ArrowRight' })
    expect(refreshedWidth()).toBe(startWidth + 76)
    expect(storedPositionsState()).toMatchObject({ widths: { date: startWidth + 76 } })
    refreshed.unmount()
  })
})

// ===== #858：列状态（同一入口 + 同一面板），以及跨表隔离 =====
describe('PositionsTab（#858 列状态：同一入口 + 同一面板）', () => {
  /** 声明顺序（= 默认生效顺序；持仓行含开仓均价列，恒 12 列） */
  const DEFAULT_KEYS = [
    'date', 'account', 'accountId', 'instrument', 'exchange', 'direction',
    'volume', 'today', 'yesterday', 'frozen', 'openPrice', 'price',
  ]

  /** 持仓均价上移一位后的生效顺序 */
  const PRICE_UP_KEYS = [
    'date', 'account', 'accountId', 'instrument', 'exchange', 'direction',
    'volume', 'today', 'yesterday', 'frozen', 'price', 'openPrice',
  ]

  let download: DownloadStub | null = null

  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    localStorage.clear()
    installViewport(1024)
  })
  afterEach(() => {
    download?.restore()
    download = null
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  async function openColumnSettings(wrapper: ReturnType<typeof mount>): Promise<void> {
    await wrapper.get('[data-test="td-open-column-settings"]').trigger('click')
  }

  it('工具条「列」按钮打开对话框：面板行 = 生效顺序的全部列（含隐藏列）', async () => {
    const wrapper = await mountLoaded()
    expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)

    await openColumnSettings(wrapper)
    expect(bodyDom().get('.ds-dialog__title').text()).toBe('列设置')
    // 面板共 12 行，行顺序 = 生效顺序（= 表头顺序）
    expect(positionsDialogKeys()).toEqual(DEFAULT_KEYS)
    expect(bodyDom().findAll('[data-test^="td-column-row-"]')).toHaveLength(12)
    expect(positionsDialogKeys()).toEqual(positionsHeaderKeys(wrapper))

    await bodyDom().get('[data-test="td-column-settings-close"]').trigger('click')
    expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('取消勾选「今仓」→ 表头与数据行立即不渲染；面板仍列出该列（否则勾不回来）', async () => {
    const wrapper = await mountLoaded()
    await openColumnSettings(wrapper)

    await bodyDom().get('[data-test="td-column-visible-today"]').trigger('change')
    await nextTick()
    // 「今仓」与总持仓 / 昨仓 / 冻结共用 --volume 类（列不增删，只能按位置取行内第 2 个数量列）
    expect(wrapper.find('[data-test="td-positions-resize-today"]').exists()).toBe(false)
    const volumeCells = wrapper.find('.stub-row .td-position')
      .findAll('.td-position__col--volume')
    expect(volumeCells).toHaveLength(4)
    expect((volumeCells[1]!.element as HTMLElement).style.display).toBe('none')
    expect((volumeCells[0]!.element as HTMLElement).style.display).not.toBe('none')
    // 面板行仍在（含隐藏列），否则用户没有任何入口把它勾回来
    expect(bodyDom().find('[data-test="td-column-row-today"]').exists()).toBe(true)
    // 一次读写：顺序（含隐藏列）与显隐在同一个状态对象里
    expect(storedPositionsState()).toMatchObject({
      version: TABLE_COLUMN_STATE_VERSION,
      order: DEFAULT_KEYS,
    })
    expect(storedPositionsState()!.visible).not.toContain('today')

    // 勾回：表头与数据行立即恢复
    await bodyDom().get('[data-test="td-column-visible-today"]').trigger('change')
    await nextTick()
    expect(wrapper.find('[data-test="td-positions-resize-today"]').exists()).toBe(true)
    expect((volumeCells[1]!.element as HTMLElement).style.display).not.toBe('none')
    wrapper.unmount()
  })

  it('上移「持仓均价」：面板 / 表头 / 数据行 flex order 三处同步（隐藏列也参与排序）', async () => {
    const wrapper = await mountLoaded()
    await openColumnSettings(wrapper)

    await bodyDom().get('[data-test="td-column-up-price"]').trigger('click')
    await nextTick()
    expect(positionsDialogKeys()).toEqual(PRICE_UP_KEYS)
    expect(positionsHeaderKeys(wrapper)).toEqual(PRICE_UP_KEYS)
    // 数据行 DOM 不重排（逐列硬编码），视觉顺序靠 flex order：第 i 个硬编码单元格的 order
    // 必须等于它在生效顺序里的位置（+1 给行选择列让位）
    expect(positionRowCellOrders(wrapper)).toEqual(
      DEFAULT_KEYS.map(key => String(PRICE_UP_KEYS.indexOf(key) + 1)),
    )
    expect(positionsHeaderOrders(wrapper)).toEqual(
      Array.from({ length: 12 }, (_, index) => String(index + 1)),
    )

    // 下移回原位：三处一起回到默认顺序
    await bodyDom().get('[data-test="td-column-down-price"]').trigger('click')
    await nextTick()
    expect(positionsDialogKeys()).toEqual(DEFAULT_KEYS)
    expect(positionsHeaderKeys(wrapper)).toEqual(DEFAULT_KEYS)
    wrapper.unmount()
  })

  it('导出列顺序跟随生效顺序，且隐藏列仍在导出里（恒为全列）', async () => {
    download = installDownloadStub()
    vi.mocked(tdApi.getPositions).mockResolvedValue(listResponse([position()]))
    const wrapper = mount(PositionsTab, { props: LIST_PROPS })
    await flushPromises()

    await openColumnSettings(wrapper)
    await bodyDom().get('[data-test="td-column-visible-today"]').trigger('change')
    await bodyDom().get('[data-test="td-column-up-price"]').trigger('click')
    await nextTick()

    await wrapper.find('[data-test="td-export-start"]').trigger('click')
    await flushPromises()
    expect(download.blobs).toHaveLength(1)
    const csv = await readCsvBlob(download.blobs[0]!)
    const labels = csv.replace(/^\uFEFF/, '').split('\r\n')[0]!.split(',')
    // 顺序 = 生效顺序（持仓均价已上移到开仓均价之前）；恒 12 列（被隐藏的「今仓」仍在导出里）
    expect(labels).toEqual([
      '日期', '账户名称', '账户 ID', '合约', '交易所', '方向', '总持仓', '今仓', '昨仓', '冻结',
      '持仓均价', '开仓均价',
    ])
    expect(labels).toHaveLength(12)
    wrapper.unmount()
  })

  it('恢复默认：直接执行（无二次确认）+ toast 撤销入口可回到恢复前状态', async () => {
    const wrapper = await mountLoaded()
    await openColumnSettings(wrapper)
    await bodyDom().get('[data-test="td-column-visible-today"]').trigger('change')
    await bodyDom().get('[data-test="td-column-up-price"]').trigger('click')
    await nextTick()
    const previousKeys = positionsDialogKeys()
    expect(wrapper.find('[data-test="td-positions-resize-today"]').exists()).toBe(false)

    await bodyDom().get('[data-test="td-column-restore-defaults"]').trigger('click')
    await nextTick()
    // 直接执行：面板仍只有这一层对话框（没有确认弹窗），状态已回默认
    expect(bodyDom().findAll('[role="dialog"]')).toHaveLength(1)
    expect(positionsDialogKeys()).toEqual(DEFAULT_KEYS)
    expect(wrapper.find('[data-test="td-positions-resize-today"]').exists()).toBe(true)
    expect(storedPositionsState()).toMatchObject({ order: DEFAULT_KEYS, visible: DEFAULT_KEYS })

    // 以既有 toast 提供撤销入口：回执 + 动作按钮「撤销」
    const toast = useToastStore()
    expect(toast.items).toHaveLength(1)
    const item = toast.items[0]!
    expect(item.message).toBe('已恢复默认列设置')
    expect(item.action?.label).toBe('撤销')

    // 撤销 = 恢复前状态原样写回（顺序 / 显隐 / 宽度都在同一份快照里）
    toast.runAction(item.id)
    await nextTick()
    expect(positionsDialogKeys()).toEqual(previousKeys)
    expect(wrapper.find('[data-test="td-positions-resize-today"]').exists()).toBe(false)
    expect(toast.items).toHaveLength(0)
    wrapper.unmount()
  })

  it('跨表隔离：改委托表不影响其它三张表（四表各写各的 pageId 条，写前重读只替换本页面）', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue(listResponse([position()]))
    vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([orderRow()]))
    // 成交 / 资金只需要「能挂载出表头」：空列表即可（表头与数据行是分开渲染的）。
    // 不复用 `listResponse([])`：它的 items 类型是 `TdPositionRow[]`，与另两张表的行类型不兼容。
    const emptyResponse = {
      available: true as const,
      trading_day: SELECTED_DAY,
      online_accounts: ['acc_a'],
      items: [],
      next_cursor: null,
    }
    vi.mocked(tdApi.getTrades).mockResolvedValue(emptyResponse)
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(emptyResponse)
    const positions = mount(PositionsTab, { props: LIST_PROPS })
    const orders = mount(OrdersTab, { props: LIST_PROPS })
    const trades = mount(TradesTab, { props: LIST_PROPS })
    const funds = mount(FundsTab, { props: { ...LIST_PROPS, today: SELECTED_DAY } })
    await flushPromises()

    /** 列状态存储的整份映射（两个 tab 共用同一个 localStorage 键） */
    const stateMap = (): Record<string, Record<string, unknown>> =>
      JSON.parse(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}')
    const ordersHeaderKeys = (): string[] =>
      orders.findAll('.td-orders__header [data-test^="td-orders-resize-"]')
        .map(handle => (handle.attributes('data-test') ?? '').replace('td-orders-resize-', ''))

    // 在**委托表**上操作：打开列设置 → 价格上移一位 + 取消勾选「时间」
    await orders.get('[data-test="td-open-column-settings"]').trigger('click')
    await bodyDom().get('[data-test="td-column-up-price"]').trigger('click')
    await bodyDom().get('[data-test="td-column-visible-time"]').trigger('change')
    await nextTick()

    const ordersState = stateMap()['trading-data:orders']!
    expect(ordersState).toMatchObject({ version: TABLE_COLUMN_STATE_VERSION })
    // 状态确实写进了委托表自己的条：价格紧邻开平之前、时间不在 visible
    const ordersOrder = ordersState.order as string[]
    expect(ordersOrder.indexOf('price')).toBe(ordersOrder.indexOf('effect') - 1)
    expect(ordersState.visible).not.toContain('time')

    // 持仓表完全不受影响：表头仍是默认 12 列顺序、12 列，且从未写过自己的状态
    expect(positionsHeaderKeys(positions)).toEqual(DEFAULT_KEYS)
    expect(positionsHeaderKeys(positions)).toHaveLength(12)
    expect(stateMap()).not.toHaveProperty('trading-data:positions')
    // 另两张表同理：列数 / 顺序都是各自 COLUMNS 的默认值，且一条状态都没写
    expect(trades.findAll('.td-trades__header .td-trade__col--head')).toHaveLength(13)
    expect(funds.findAll('.td-funds__header .td-fund__col--head')).toHaveLength(10)
    expect(stateMap()).not.toHaveProperty('trading-data:trades')
    expect(stateMap()).not.toHaveProperty('trading-data:funds')

    // 反向：在**持仓表**隐藏「今仓」→ 写前重读只替换本页面，委托表的 order / visible 原样保留
    await positions.get('[data-test="td-open-column-settings"]').trigger('click')
    await bodyDom().get('[data-test="td-column-visible-today"]').trigger('change')
    await nextTick()

    expect(stateMap()['trading-data:orders']).toEqual(ordersState)
    expect(stateMap()['trading-data:positions']).toMatchObject({
      version: TABLE_COLUMN_STATE_VERSION,
      order: DEFAULT_KEYS,
    })
    expect(stateMap()['trading-data:positions']!.visible).toHaveLength(11)
    expect(stateMap()['trading-data:positions']!.visible).not.toContain('today')
    // 两张表的渲染面各自独立：持仓表少「今仓」；委托表仍是 15 列减掉被隐藏的「时间」= 14
    expect(positionsHeaderKeys(positions)).toHaveLength(11)
    expect(ordersHeaderKeys()).toHaveLength(14)
    expect(ordersHeaderKeys()).toContain('price')
    expect(ordersHeaderKeys()).not.toContain('time')
    // 四表互不干扰的收口断言：整份键里只有这两张表各有自己的一条，另两张表始终没被写过
    expect(Object.keys(stateMap()).sort()).toEqual([
      'trading-data:orders',
      'trading-data:positions',
    ])
    expect(trades.findAll('.td-trades__header .td-trade__col--head')).toHaveLength(13)
    expect(funds.findAll('.td-funds__header .td-fund__col--head')).toHaveLength(10)
    trades.unmount()
    funds.unmount()
    positions.unmount()
    orders.unmount()
  })
})

// ===== #1176：持仓表接入共享列宽引擎（按已加载行内容测宽 / 夹 64–640 / 截断 title / 双击重置 / 选择列固定）=====
describe('PositionsTab 共享列宽引擎（#1176）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    localStorage.clear()
    installViewport(1024)
  })
  afterEach(() => {
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  it('默认列宽按表头 + 已加载行最宽内容测宽并夹 64–640：instrument 40 字符 → 344px、80 字符 → 640px', async () => {
    const headerWidthOf = (wrapper: ReturnType<typeof mount>, selector: string): string =>
      (wrapper.find(selector).element as HTMLElement).style.width

    vi.mocked(tdApi.getPositions).mockResolvedValueOnce(listResponse([
      position({ instrument_id: 'p'.repeat(40) }),
    ]))
    const forty = mount(PositionsTab, { props: LIST_PROPS })
    await flushPromises()
    // 40 个 ASCII * 8px + 24px 内边距 = 344px（表头 26 / 无显式 minWidth，均不占优）
    expect(headerWidthOf(forty, '.td-positions__header .td-position__col--instrument')).toBe('344px')
    expect(headerWidthOf(forty, '.stub-row .td-position__col--instrument')).toBe('344px')
    forty.unmount()

    vi.mocked(tdApi.getPositions).mockResolvedValueOnce(listResponse([
      position({ instrument_id: 'p'.repeat(80) }),
    ]))
    const eighty = mount(PositionsTab, { props: LIST_PROPS })
    await flushPromises()
    // 80 个 ASCII * 8px + 24px = 664px → 夹到 640px；表头与数据行同宽
    expect(headerWidthOf(eighty, '.td-positions__header .td-position__col--instrument')).toBe('640px')
    expect(headerWidthOf(eighty, '.stub-row .td-position__col--instrument')).toBe('640px')
    eighty.unmount()
  })

  it('超 640 截断的数据单元格 title = 展示全文；未截断与短值列不挂 title', async () => {
    const longInstrument = 'p'.repeat(80)
    vi.mocked(tdApi.getPositions).mockResolvedValueOnce(listResponse([
      position({ instrument_id: longInstrument }),
    ]))
    const truncated = mount(PositionsTab, { props: LIST_PROPS })
    await flushPromises()
    const truncatedCell = truncated.find('.stub-row .td-position__col--instrument')
    expect(truncatedCell.text()).toBe(longInstrument)
    // 合约列保留既有悬停信息：截断时给「合约 · 交易所」
    expect(truncatedCell.attributes('title')).toBe(`${longInstrument} · SHFE`)
    // 短值列未截断：不给多余 title
    expect(truncated.find('.stub-row .td-position__col--date').attributes('title')).toBeUndefined()
    expect(truncated.find('.stub-row .td-position__col--exchange').attributes('title')).toBeUndefined()
    truncated.unmount()

    const fortyInstrument = 'p'.repeat(40)
    vi.mocked(tdApi.getPositions).mockResolvedValueOnce(listResponse([
      position({ instrument_id: fortyInstrument }),
    ]))
    const untruncated = mount(PositionsTab, { props: LIST_PROPS })
    await flushPromises()
    // 40 字符 = 320px = 列宽 344 − 24（引擎截断阈值内）：未截断，不给 title
    expect(untruncated.find('.stub-row .td-position__col--instrument').text()).toBe(fortyInstrument)
    expect(untruncated.find('.stub-row .td-position__col--instrument').attributes('title')).toBeUndefined()
    expect(untruncated.find('.stub-row .td-position__col--date').attributes('title')).toBeUndefined()
    expect(untruncated.find('.stub-row .td-position__col--exchange').attributes('title')).toBeUndefined()
    untruncated.unmount()
  })

  it('双击列边界重置：清掉该列覆盖、回到自适应宽度，持久化 widths 清空', async () => {
    const wrapper = await mountLoaded()
    const dateHeader = (): HTMLElement =>
      wrapper.find('.td-positions__header .td-position__col--date').element as HTMLElement
    // 日期列自适应宽度：max(表头 26, 行文本 80) + 24 = 104px
    expect(dateHeader().style.width).toBe('104px')

    const handle = wrapper.find('[data-test="td-positions-resize-date"]')
    expect(handle.attributes('aria-valuemin')).toBe('64')
    expect(handle.attributes('aria-valuemax')).toBe('1200')
    expect(handle.attributes('aria-valuenow')).toBe('104')
    await handle.trigger('keydown', { key: 'ArrowRight' })
    expect(dateHeader().style.width).toBe('120px')
    expect(handle.attributes('aria-valuenow')).toBe('120')
    expect(storedPositionsState()!.widths).toEqual({ date: 120 })

    await handle.trigger('dblclick')
    expect(dateHeader().style.width).toBe('104px')
    expect(handle.attributes('aria-valuenow')).toBe('104')
    expect(storedPositionsState()!.widths).toEqual({})
    wrapper.unmount()
  })

  it('覆盖不随新数据变化：覆盖列保持用户值，未覆盖列随已加载行内容重新自适应', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValueOnce(listResponse([position()]))
    const wrapper = mount(PositionsTab, { props: LIST_PROPS })
    await flushPromises()

    const widthOf = (key: string): string =>
      (wrapper.find(`.td-positions__header .td-position__col--${key}`).element as HTMLElement).style.width

    // 默认短值：instrument = max(表头 26, 'rb2601' 48) + 24 = 72px；
    // exchange = max(表头 39, 'SHFE' 32) + 24 = 63 → 夹下限 64px
    expect(widthOf('instrument')).toBe('72px')
    expect(widthOf('exchange')).toBe('64px')

    // 键盘 ArrowRight 覆盖 instrument → 72 + 16 = 88px
    await wrapper.find('[data-test="td-positions-resize-instrument"]').trigger('keydown', { key: 'ArrowRight' })
    expect(widthOf('instrument')).toBe('88px')
    expect(storedPositionsState()!.widths).toEqual({ instrument: 88 })

    // 切交易日重拉：两列内容都变长（若重新自适应，两列都会到 344px）
    vi.mocked(tdApi.getPositions).mockResolvedValueOnce(listResponse([
      position({
        date: '20261008',
        instrument_id: 'p'.repeat(40),
        exchange_id: 'E'.repeat(40),
      }),
    ]))
    await wrapper.setProps({ date: '20261008' })
    await flushPromises()

    // 覆盖列保持用户覆盖值（不被新内容的 344px 拉宽）
    expect(widthOf('instrument')).toBe('88px')
    // 未覆盖列按新的已加载行内容重新测宽：40 * 8 + 24 = 344px
    expect(widthOf('exchange')).toBe('344px')
    expect(storedPositionsState()!.widths).toEqual({ instrument: 88 })
    wrapper.unmount()
  })

  it('行选择列固定 24px 工具列：无行内宽度、不参与可调宽手柄与列设置', async () => {
    const wrapper = await mountLoaded()
    const selectHeader = wrapper.find('.td-positions__header .td-position__col--select')
    expect(selectHeader.exists()).toBe(true)
    expect((selectHeader.element as HTMLElement).style.width).toBe('')
    expect(selectHeader.find('[data-test^="td-positions-resize-"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-positions-resize-select"]').exists()).toBe(false)

    const selectCell = wrapper.find('.stub-row .td-position .td-position__col--select')
    expect(selectCell.exists()).toBe(true)
    expect((selectCell.element as HTMLElement).style.width).toBe('')
    expect(selectCell.find('[data-test^="td-positions-resize-"]').exists()).toBe(false)

    // 可调宽手柄已换成共享组件（旧内联 .td-position__resizer 不再渲染）
    expect(wrapper.find('.td-position__resizer').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-positions-resize-instrument"]').classes()).toContain('ds-col-resizer')

    // 不在 COLUMNS 里：表头只有 12 个可调宽手柄，列设置面板没有「行选择」列（恒 12 列）
    expect(positionsHeaderKeys(wrapper)).toHaveLength(12)
    expect(positionsHeaderKeys(wrapper)).not.toContain('select')
    await wrapper.get('[data-test="td-open-column-settings"]').trigger('click')
    expect(bodyDom().find('[data-test="td-column-row-select"]').exists()).toBe(false)
    expect(bodyDom().findAll('[data-test^="td-column-row-"]')).toHaveLength(12)
    await bodyDom().get('[data-test="td-column-settings-close"]').trigger('click')

    // 固定宽度来自样式规则（jsdom 无布局，沿用源码规则断言）
    expect(styleRuleBody('.td-position__col--select')).toContain('flex: 0 0 24px')
    wrapper.unmount()
  })
})

// ===== #1369：行排序（共享实现 useTableRowSort + SortableColumnHeader）=====
describe('PositionsTab 行排序（#1369，共享实现 useTableRowSort）', () => {
  /** 持仓列声明顺序（12 个可见数据列，全部可排） */
  const POSITION_KEYS = [
    'date', 'account', 'accountId', 'instrument', 'exchange', 'direction',
    'volume', 'today', 'yesterday', 'frozen', 'openPrice', 'price',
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

  async function mountSort(
    rows: TdPositionRow[],
    overrides: Record<string, unknown> = {},
  ): Promise<ReturnType<typeof mount>> {
    vi.mocked(tdApi.getPositions).mockResolvedValue(listResponse(rows))
    const wrapper = mount(PositionsTab, { props: props(overrides) })
    await flushPromises()
    return wrapper
  }

  /** 表头数据列格（`role="columnheader"`）：由该列排序按钮反查 */
  function headerCellOf(wrapper: ReturnType<typeof mount>, key: string): HTMLElement {
    const button = wrapper.get(`[data-test="td-positions-sort-${key}"]`).element
    const cell = button.closest('[role="columnheader"]')
    expect(cell, `缺少 ${key} 的列头`).not.toBeNull()
    return cell as HTMLElement
  }

  function headerWidthOf(wrapper: ReturnType<typeof mount>, key: string): string {
    return headerCellOf(wrapper, key).style.width
  }

  function indicatorOf(wrapper: ReturnType<typeof mount>, key: string): string {
    return wrapper.get(`[data-test="td-positions-sort-${key}"] .ds-sort-header__indicator`).text()
  }

  async function clickSort(wrapper: ReturnType<typeof mount>, key: string): Promise<void> {
    await wrapper.get(`[data-test="td-positions-sort-${key}"]`).trigger('click')
  }

  /** 当前渲染行序（行 key = account|instrument|direction） */
  function rowKeys(wrapper: ReturnType<typeof mount>): string[] {
    return wrapper.findAll('.stub-row').map(row => row.attributes('data-position-key') ?? '')
  }

  /** 跨表隔离用例的资金行夹具（持仓 spec 只在一个用例里挂 FundsTab） */
  function fundSortRow(
    overrides: { account_id: string; balance: number; seq: number },
  ): TdTradingAccountRow {
    return {
      account_id: overrides.account_id,
      date: SELECTED_DAY,
      has_data: true,
      balance: overrides.balance,
      available: null,
      frozen: null,
      commission: null,
      margin: null,
      withdraw_quota: null,
      deposit: null,
      withdraw: null,
      seq: overrides.seq,
    }
  }

  it('表头结构：12 个数据列都有共享排序按钮、role=columnheader 且 aria-sort=none；行首选择列无排序入口、无 aria-sort', async () => {
    const wrapper = await mountSort([
      position(),
      position({ instrument_id: 'ag2601', direction: 'Short', seq: 8 }),
    ])
    const header = wrapper.get('.td-positions__header')
    expect(header.attributes('role')).toBe('row')
    // ARIA table 上下文完整：table > row(rowgroup) > cell/columnheader（aria-sort 需合法父级）
    expect(wrapper.get('.td-positions__grid').attributes('role')).toBe('table')
    expect(wrapper.get('.td-positions__body').attributes('role')).toBe('rowgroup')

    // 行首选择列是工具列：有 role=columnheader，但不可排（无 aria-sort、无排序按钮）
    const select = header.get('.td-position__col--select')
    expect(select.attributes('role')).toBe('columnheader')
    expect(select.attributes('aria-sort')).toBeUndefined()
    expect(select.find('.ds-sort-header').exists()).toBe(false)
    expect(select.findAll('button')).toHaveLength(0)

    const columns: ReadonlyArray<readonly [string, string]> = [
      ['date', '日期'],
      ['account', '账户名称'],
      ['accountId', '账户 ID'],
      ['instrument', '合约'],
      ['exchange', '交易所'],
      ['direction', '方向'],
      ['volume', '总持仓'],
      ['today', '今仓'],
      ['yesterday', '昨仓'],
      ['frozen', '冻结'],
      ['openPrice', '开仓均价'],
      ['price', '持仓均价'],
    ]
    const dataHeaders = header.findAll('.td-position__col--head')
    expect(dataHeaders).toHaveLength(columns.length)
    for (const [index, [key, label]] of columns.entries()) {
      const cell = dataHeaders[index]!
      expect(cell.attributes('role')).toBe('columnheader')
      expect(cell.attributes('aria-sort')).toBe('none')
      const sortButton = cell.get(`[data-test="td-positions-sort-${key}"]`)
      expect(sortButton.element.tagName).toBe('BUTTON')
      expect(sortButton.classes()).toContain('ds-sort-header')
      expect(sortButton.attributes('type')).toBe('button')
      expect(sortButton.attributes('title')).toBe('点击排序：升序 → 降序 → 默认')
      expect(sortButton.get('.ds-sort-header__label').text()).toBe(label)
      expect(sortButton.get('.ds-sort-header__indicator').text()).toBe('')
      // 列宽手柄与排序按钮同级：手柄不在按钮内，二者直接挂在列头格下
      const resizer = cell.get(`[data-test="td-positions-resize-${key}"]`)
      expect(resizer.classes()).toContain('ds-col-resizer')
      expect(sortButton.find('.ds-col-resizer').exists()).toBe(false)
      expect(sortButton.element.parentElement).toBe(cell.element)
      expect(resizer.element.parentElement).toBe(cell.element)
    }
    // 整个表头只有 12 个排序按钮（选择列没有）
    expect(header.findAll('button.ds-sort-header')).toHaveLength(12)
    // 数据行 / 单元格同样补齐 table 语义；账户名称单元格的 cell 容器不吞掉 TdAccountCell 的按钮语义
    const dataRows = wrapper.findAll('.td-position')
    expect(dataRows.length).toBeGreaterThan(0)
    for (const row of dataRows) {
      expect(row.attributes('role')).toBe('row')
      expect(row.findAll('[role="cell"]')).toHaveLength(13)
      const accountWrap = row.get('.td-position__cell-role')
      expect(accountWrap.attributes('role')).toBe('cell')
      expect(accountWrap.get('button.td-account-cell').attributes('role')).toBeUndefined()
      expect(accountWrap.get('.td-position__col--account').element).toBe(
        accountWrap.get('button.td-account-cell').element)
    }
    wrapper.unmount()
  })

  it('三态循环：升序 → 降序 → 取消回默认行序；指示器与 aria-sort 同步；切另一列从升序开始且前序列回 none', async () => {
    const wrapper = await mountSort([
      position({ account_id: 'acc_a', instrument_id: 'rb2601', volume: 10, seq: 1 }),
      position({ account_id: 'acc_a', instrument_id: 'ag2601', volume: 9, seq: 2 }),
      position({ account_id: 'acc_a', instrument_id: 'cu2601', volume: 2, seq: 3 }),
    ])
    // 默认行序 = 服务端顺序 (account, instrument, direction)：ag2601、cu2601、rb2601
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|ag2601|Long', 'acc_a|cu2601|Long', 'acc_a|rb2601|Long',
    ])
    expect(headerCellOf(wrapper, 'volume').getAttribute('aria-sort')).toBe('none')
    expect(indicatorOf(wrapper, 'volume')).toBe('')

    // 第一次点击：按总持仓数值升序（2 → 9 → 10），▲
    await clickSort(wrapper, 'volume')
    expect(headerCellOf(wrapper, 'volume').getAttribute('aria-sort')).toBe('ascending')
    expect(indicatorOf(wrapper, 'volume')).toBe('▲')
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|cu2601|Long', 'acc_a|ag2601|Long', 'acc_a|rb2601|Long',
    ])
    expect(headerCellOf(wrapper, 'instrument').getAttribute('aria-sort')).toBe('none')

    // 第二次点击：降序（10 → 9 → 2），▼
    await clickSort(wrapper, 'volume')
    expect(headerCellOf(wrapper, 'volume').getAttribute('aria-sort')).toBe('descending')
    expect(indicatorOf(wrapper, 'volume')).toBe('▼')
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|rb2601|Long', 'acc_a|ag2601|Long', 'acc_a|cu2601|Long',
    ])

    // 第三次点击：取消回默认行序，指示器清空、aria-sort 回 none
    await clickSort(wrapper, 'volume')
    expect(headerCellOf(wrapper, 'volume').getAttribute('aria-sort')).toBe('none')
    expect(indicatorOf(wrapper, 'volume')).toBe('')
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|ag2601|Long', 'acc_a|cu2601|Long', 'acc_a|rb2601|Long',
    ])

    // 点另一列（合约）：从该列升序开始；原排序列回 none 且指示器清空
    await clickSort(wrapper, 'volume')
    await clickSort(wrapper, 'instrument')
    expect(headerCellOf(wrapper, 'instrument').getAttribute('aria-sort')).toBe('ascending')
    expect(indicatorOf(wrapper, 'instrument')).toBe('▲')
    expect(headerCellOf(wrapper, 'volume').getAttribute('aria-sort')).toBe('none')
    expect(indicatorOf(wrapper, 'volume')).toBe('')
    // 合约文本码点升序：ag2601 → cu2601 → rb2601
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|ag2601|Long', 'acc_a|cu2601|Long', 'acc_a|rb2601|Long',
    ])
    wrapper.unmount()
  })

  it('点击区与列宽手柄分离：点排序按钮不改列宽/不触发拖拽；在手柄上 mousedown/click 不改排序', async () => {
    const wrapper = await mountSort([
      position({ account_id: 'acc_a', date: '20261009', instrument_id: 'rb2601', seq: 1 }),
      position({ account_id: 'acc_b', date: '20261001', instrument_id: 'rb2601', seq: 2 }),
    ])
    const widthBefore = headerWidthOf(wrapper, 'date')
    expect(widthBefore).toMatch(/^\d+px$/)
    // 默认行序：acc_a → acc_b；按日期升序后 acc_b（20261001）在前
    expect(rowKeys(wrapper)).toEqual(['acc_a|rb2601|Long', 'acc_b|rb2601|Long'])

    // 点日期列排序按钮：只排序，宽度不变、不进入拖拽态、不写列状态存储
    await clickSort(wrapper, 'date')
    expect(headerCellOf(wrapper, 'date').getAttribute('aria-sort')).toBe('ascending')
    expect(rowKeys(wrapper)).toEqual(['acc_b|rb2601|Long', 'acc_a|rb2601|Long'])
    expect(headerWidthOf(wrapper, 'date')).toBe(widthBefore)
    expect(wrapper.classes()).not.toContain('td-positions--resizing')
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBeNull()

    // 在列宽手柄上 mousedown / click：不触发排序（aria-sort 与行序不变、宽度不变）
    const resizer = wrapper.get('[data-test="td-positions-resize-date"]')
    resizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 200, button: 0, bubbles: true }))
    resizer.element.dispatchEvent(new MouseEvent('click', { bubbles: true }))
    window.dispatchEvent(new MouseEvent('mouseup'))
    await nextTick()
    expect(headerCellOf(wrapper, 'date').getAttribute('aria-sort')).toBe('ascending')
    expect(indicatorOf(wrapper, 'date')).toBe('▲')
    expect(rowKeys(wrapper)).toEqual(['acc_b|rb2601|Long', 'acc_a|rb2601|Long'])
    expect(headerWidthOf(wrapper, 'date')).toBe(widthBefore)
    wrapper.unmount()
  })

  it('方向枚举按定义序（Long → Short → Net → Unknown），降序整列反转且 tie-break 不反转', async () => {
    const wrapper = await mountSort([
      position({ account_id: 'acc_b', instrument_id: 'rb2601', direction: 'Long', volume: 1, seq: 1 }),
      position({ account_id: 'acc_a', instrument_id: 'ag2601', direction: 'Long', volume: 1, seq: 2 }),
      position({ account_id: 'acc_a', instrument_id: 'zn2601', direction: 'Short', volume: 1, seq: 3 }),
      position({ account_id: 'acc_a', instrument_id: 'cu2601', direction: 'Net', volume: 1, seq: 4 }),
      position({ account_id: 'acc_a', instrument_id: 'al2601', direction: 'Unknown', volume: 1, seq: 5 }),
    ])
    await clickSort(wrapper, 'direction')
    // 定义序 Long(0) → Short(1) → Net(2) → Unknown(3)；同在 Long 的两行按业务键升序
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|ag2601|Long',
      'acc_b|rb2601|Long',
      'acc_a|zn2601|Short',
      'acc_a|cu2601|Net',
      'acc_a|al2601|Unknown',
    ])
    await clickSort(wrapper, 'direction')
    // 降序 = 定义序整列反转；同值 Long 的 tie-break 仍是升序（不随方向反转）
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|al2601|Unknown',
      'acc_a|cu2601|Net',
      'acc_a|zn2601|Short',
      'acc_a|ag2601|Long',
      'acc_b|rb2601|Long',
    ])
    wrapper.unmount()
  })

  it('数值列按数值而非字符串：volume 9 在 10 之前；price / openPrice / 今昨冻结都按行内字段数值', async () => {
    const wrapper = await mountSort([
      position({
        account_id: 'acc_a', instrument_id: 'rb2601', volume: 10,
        price: 1000, open_price: 950, price_decimals: 1,
        today_volume: 3, yd_volume: 30, frozen_volume: 4, seq: 1,
      }),
      position({
        account_id: 'acc_a', instrument_id: 'cu2601', volume: 9,
        price: 900, open_price: 1000, price_decimals: 1,
        today_volume: 30, yd_volume: 4, frozen_volume: 3, seq: 2,
      }),
      position({
        account_id: 'acc_b', instrument_id: 'rb2601', volume: 2,
        price: 100, open_price: 90, price_decimals: 1,
        today_volume: 4, yd_volume: 3, frozen_volume: 30, seq: 3,
      }),
    ])
    await clickSort(wrapper, 'volume')
    // 数值升序 2 → 9 → 10（字符串序会把 '10' 排在 '2' 前）
    expect(rowKeys(wrapper)).toEqual([
      'acc_b|rb2601|Long', 'acc_a|cu2601|Long', 'acc_a|rb2601|Long',
    ])
    await clickSort(wrapper, 'volume')
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|rb2601|Long', 'acc_a|cu2601|Long', 'acc_b|rb2601|Long',
    ])
    // price 数值升序：100 → 900 → 1000（显示字符串 '1,000' 之类不参与）
    await clickSort(wrapper, 'price')
    expect(rowKeys(wrapper)).toEqual([
      'acc_b|rb2601|Long', 'acc_a|cu2601|Long', 'acc_a|rb2601|Long',
    ])
    // openPrice 数值升序：90 → 950 → 1000
    await clickSort(wrapper, 'openPrice')
    expect(rowKeys(wrapper)).toEqual([
      'acc_b|rb2601|Long', 'acc_a|rb2601|Long', 'acc_a|cu2601|Long',
    ])
    // 今仓：3（rb）→ 4（acc_b rb）→ 30（cu）
    await clickSort(wrapper, 'today')
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|rb2601|Long', 'acc_b|rb2601|Long', 'acc_a|cu2601|Long',
    ])
    // 昨仓：3（acc_b rb）→ 4（cu）→ 30（rb）
    await clickSort(wrapper, 'yesterday')
    expect(rowKeys(wrapper)).toEqual([
      'acc_b|rb2601|Long', 'acc_a|cu2601|Long', 'acc_a|rb2601|Long',
    ])
    // 冻结：3（cu）→ 4（rb）→ 30（acc_b rb）
    await clickSort(wrapper, 'frozen')
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|cu2601|Long', 'acc_a|rb2601|Long', 'acc_b|rb2601|Long',
    ])
    wrapper.unmount()
  })

  it('账户名称列按展示文本排序（accountMeta 名称，空名回落 account_id；码点序）', async () => {
    const accountMeta = [
      meta({ account_id: 'acc_a', account_name: '甲账户' }),
      meta({ account_id: 'acc_b', account_name: '乙账户' }),
      meta({ account_id: 'acc_c', account_name: '' }),
    ]
    const wrapper = await mountSort([
      position({ account_id: 'acc_a', instrument_id: 'rb2601', seq: 1 }),
      position({ account_id: 'acc_b', instrument_id: 'rb2601', seq: 2 }),
      position({ account_id: 'acc_c', instrument_id: 'rb2601', seq: 3 }),
    ], { accountMeta, accountOptions: ['acc_a', 'acc_b', 'acc_c'] })
    // 默认 = 服务端顺序 (account_id)：acc_a、acc_b、acc_c
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|rb2601|Long', 'acc_b|rb2601|Long', 'acc_c|rb2601|Long',
    ])
    await clickSort(wrapper, 'account')
    // 展示名码点序：'acc_c'(U+0061) < '乙账户'(U+4E59) < '甲账户'(U+7532)
    expect(rowKeys(wrapper)).toEqual([
      'acc_c|rb2601|Long', 'acc_b|rb2601|Long', 'acc_a|rb2601|Long',
    ])
    expect(wrapper.findAll('.stub-row .td-position__col--account').map(cell => cell.text()))
      .toEqual(['acc_c', '乙账户', '甲账户'])
    await clickSort(wrapper, 'account')
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|rb2601|Long', 'acc_b|rb2601|Long', 'acc_c|rb2601|Long',
    ])
    // 账户 ID 列按行内原值（与展示名序不同）
    await clickSort(wrapper, 'accountId')
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|rb2601|Long', 'acc_b|rb2601|Long', 'acc_c|rb2601|Long',
    ])
    await clickSort(wrapper, 'accountId')
    expect(rowKeys(wrapper)).toEqual([
      'acc_c|rb2601|Long', 'acc_b|rb2601|Long', 'acc_a|rb2601|Long',
    ])
    wrapper.unmount()
  })

  it('合约文本按 UTF-8 码点序：非 BMP 字符 U+10000 排在 U+E000 之后（不是 JS UTF-16 序）', async () => {
    const wrapper = await mountSort([
      position({ account_id: 'acc_a', instrument_id: 'ag2601', exchange_id: 'INE', seq: 1 }),
      position({ account_id: 'acc_a', instrument_id: 'RB2601', exchange_id: 'CZCE', seq: 2 }),
      position({ account_id: 'acc_a', instrument_id: '\uE000X', exchange_id: 'SHFE', seq: 3 }),
      position({ account_id: 'acc_a', instrument_id: '\u{10000}X', exchange_id: 'GFEX', seq: 4 }),
    ])
    await clickSort(wrapper, 'instrument')
    // 码点序：'RB2601'(U+0052) < 'ag2601'(U+0061) < U+E000 < U+10000
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|RB2601|Long',
      'acc_a|ag2601|Long',
      'acc_a|\uE000X|Long',
      'acc_a|\u{10000}X|Long',
    ])
    await clickSort(wrapper, 'instrument')
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|\u{10000}X|Long',
      'acc_a|\uE000X|Long',
      'acc_a|ag2601|Long',
      'acc_a|RB2601|Long',
    ])
    // 交易所列按 text 原值码点升序：CZCE < GFEX < INE < SHFE
    await clickSort(wrapper, 'exchange')
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|RB2601|Long',
      'acc_a|\u{10000}X|Long',
      'acc_a|ag2601|Long',
      'acc_a|\uE000X|Long',
    ])
    wrapper.unmount()
  })

  it('日期列按原始 YYYYMMDD 文本排序；展示格式保持 YYYY-MM-DD 不变', async () => {
    const wrapper = await mountSort([
      position({ account_id: 'acc_a', instrument_id: 'rb2601', date: '20261009', seq: 1 }),
      position({ account_id: 'acc_a', instrument_id: 'cu2601', date: '20260930', seq: 2 }),
      position({ account_id: 'acc_a', instrument_id: 'ag2601', date: '20261001', seq: 3 }),
    ])
    await clickSort(wrapper, 'date')
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|cu2601|Long', 'acc_a|ag2601|Long', 'acc_a|rb2601|Long',
    ])
    expect(wrapper.findAll('.stub-row .td-position__col--date').map(cell => cell.text()))
      .toEqual(['2026-09-30', '2026-10-01', '2026-10-09'])
    await clickSort(wrapper, 'date')
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|rb2601|Long', 'acc_a|ag2601|Long', 'acc_a|cu2601|Long',
    ])
    wrapper.unmount()
  })

  it('稳定 tie-break 恒升序：同 volume 行按 account|instrument|direction 升序，升序/降序都一样', async () => {
    const wrapper = await mountSort([
      position({ account_id: 'acc_b', instrument_id: 'rb2601', volume: 5, seq: 1 }),
      position({ account_id: 'acc_a', instrument_id: 'zn2601', volume: 5, seq: 2 }),
      position({ account_id: 'acc_a', instrument_id: 'ag2601', volume: 5, seq: 3 }),
      position({ account_id: 'acc_c', instrument_id: 'cu2601', volume: 10, seq: 4 }),
    ])
    await clickSort(wrapper, 'volume')
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|ag2601|Long',
      'acc_a|zn2601|Long',
      'acc_b|rb2601|Long',
      'acc_c|cu2601|Long',
    ])
    await clickSort(wrapper, 'volume')
    // 降序：volume 10 在前；同值 5 的分组仍按 tie-break 升序（不反转）
    expect(rowKeys(wrapper)).toEqual([
      'acc_c|cu2601|Long',
      'acc_a|ag2601|Long',
      'acc_a|zn2601|Long',
      'acc_b|rb2601|Long',
    ])
    wrapper.unmount()
  })

  it('持久化：登录用户按 dztrader:table-row-sort:v1:<user_id> 记录；重挂载恢复排序/行序/指示器/aria-sort', async () => {
    signInAs(7)
    const rows = [
      position({ account_id: 'acc_a', instrument_id: 'rb2601', volume: 10, seq: 1 }),
      position({ account_id: 'acc_a', instrument_id: 'cu2601', volume: 2, seq: 2 }),
      position({ account_id: 'acc_b', instrument_id: 'rb2601', volume: 5, seq: 3 }),
    ]
    const sortedOrder = ['acc_a|rb2601|Long', 'acc_b|rb2601|Long', 'acc_a|cu2601|Long']
    const first = await mountSort(rows)
    await clickSort(first, 'volume')
    await clickSort(first, 'volume')
    expect(headerCellOf(first, 'volume').getAttribute('aria-sort')).toBe('descending')
    expect(indicatorOf(first, 'volume')).toBe('▼')
    expect(rowKeys(first)).toEqual(sortedOrder)
    expect(localStorage.getItem(`${ROW_SORT_STORAGE_KEY}:7`)).toBe(
      '{"trading-data:positions":{"key":"volume","dir":"desc"}}')
    expect(localStorage.getItem(ROW_SORT_STORAGE_KEY)).toBeNull()
    // 排序不写列状态存储
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBeNull()
    expect(localStorage.getItem(`${TABLE_COLUMN_STATE_STORAGE_KEY}:7`)).toBeNull()
    first.unmount()

    // 重新挂载（刷新 / 重开页面等价）：恢复排序列、方向、行序、指示器与 aria-sort
    const second = await mountSort(rows)
    expect(headerCellOf(second, 'volume').getAttribute('aria-sort')).toBe('descending')
    expect(indicatorOf(second, 'volume')).toBe('▼')
    expect(rowKeys(second)).toEqual(sortedOrder)
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBeNull()
    expect(localStorage.getItem(`${TABLE_COLUMN_STATE_STORAGE_KEY}:7`)).toBeNull()
    second.unmount()
  })

  it('页面隔离与换用户隔离：positions 与 funds 各存各条；换用户读不到上一用户排序', async () => {
    signInAs(7)
    vi.mocked(tdApi.getPositions).mockResolvedValue(listResponse([
      position({ account_id: 'acc_a', instrument_id: 'cu2601', volume: 9, seq: 1 }),
      position({ account_id: 'acc_a', instrument_id: 'ag2601', volume: 10, seq: 2 }),
    ]))
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue({
      available: true as const,
      trading_day: SELECTED_DAY,
      online_accounts: ['acc_a', 'acc_b'],
      items: [
        fundSortRow({ account_id: 'acc_a', balance: 1000, seq: 1 }),
        fundSortRow({ account_id: 'acc_b', balance: 900, seq: 2 }),
      ],
      next_cursor: null,
    })
    const positions = mount(PositionsTab, { props: LIST_PROPS })
    const funds = mount(FundsTab, { props: { ...LIST_PROPS, today: SELECTED_DAY } })
    await flushPromises()

    await positions.get('[data-test="td-positions-sort-volume"]').trigger('click')
    await funds.get('[data-test="td-funds-sort-balance"]').trigger('click')
    expect(positions.findAll('.stub-row').map(row => row.attributes('data-position-key'))).toEqual([
      'acc_a|cu2601|Long', 'acc_a|ag2601|Long',
    ])
    expect(funds.findAll('.td-fund').map(row => row.attributes('data-account-id'))).toEqual([
      'acc_b', 'acc_a',
    ])
    expect(JSON.parse(localStorage.getItem(`${ROW_SORT_STORAGE_KEY}:7`)!)).toEqual({
      'trading-data:positions': { key: 'volume', dir: 'asc' },
      'trading-data:funds': { key: 'balance', dir: 'asc' },
    })
    expect(localStorage.getItem(ROW_SORT_STORAGE_KEY)).toBeNull()
    positions.unmount()
    funds.unmount()

    // 换用户（id 8）：读不到上一用户（id 7）的排序，回默认行序、aria-sort=none
    signInAs(8)
    const other = await mountSort([
      position({ account_id: 'acc_a', instrument_id: 'cu2601', volume: 9, seq: 1 }),
      position({ account_id: 'acc_a', instrument_id: 'ag2601', volume: 10, seq: 2 }),
    ])
    expect(headerCellOf(other, 'volume').getAttribute('aria-sort')).toBe('none')
    expect(indicatorOf(other, 'volume')).toBe('')
    expect(rowKeys(other)).toEqual(['acc_a|ag2601|Long', 'acc_a|cu2601|Long'])
    expect(localStorage.getItem(`${ROW_SORT_STORAGE_KEY}:8`)).toBeNull()
    expect(localStorage.getItem(`${ROW_SORT_STORAGE_KEY}:7`)).toBe(
      '{"trading-data:positions":{"key":"volume","dir":"asc"},'
      + '"trading-data:funds":{"key":"balance","dir":"asc"}}')
    other.unmount()
  })

  it('匿名（未登录）持久化到无后缀键；排序不写列状态存储', async () => {
    const wrapper = await mountSort([
      position({ account_id: 'acc_a', instrument_id: 'rb2601', volume: 10, seq: 1 }),
      position({ account_id: 'acc_a', instrument_id: 'ag2601', volume: 9, seq: 2 }),
    ])
    await clickSort(wrapper, 'volume')
    expect(JSON.parse(localStorage.getItem(ROW_SORT_STORAGE_KEY)!)).toEqual({
      'trading-data:positions': { key: 'volume', dir: 'asc' },
    })
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBeNull()
    wrapper.unmount()
  })

  it('未排序默认行序不变；排序只改行序：列顺序/显隐/列宽与列状态对象完全不变，取消回默认', async () => {
    const seedOrder = [
      'date', 'account', 'accountId', 'instrument', 'exchange', 'direction',
      'volume', 'today', 'yesterday', 'frozen', 'price', 'openPrice',
    ]
    const seedVisible = seedOrder.filter(key => key !== 'today')
    const rawBefore = JSON.stringify({
      'trading-data:positions': {
        version: TABLE_COLUMN_STATE_VERSION,
        order: seedOrder,
        visible: seedVisible,
        widths: { date: 180, volume: 90 },
      },
    })
    localStorage.setItem(TABLE_COLUMN_STATE_STORAGE_KEY, rawBefore)

    const wrapper = await mountSort([
      position({ account_id: 'acc_a', instrument_id: 'ag2601', volume: 2, seq: 1 }),
      position({ account_id: 'acc_a', instrument_id: 'cu2601', volume: 10, seq: 2 }),
      position({ account_id: 'acc_b', instrument_id: 'rb2601', volume: 5, seq: 3 }),
    ])
    // 默认行序 = 服务端顺序；表头按已存列状态（今仓隐藏、持仓均价在开仓均价前）
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|ag2601|Long', 'acc_a|cu2601|Long', 'acc_b|rb2601|Long',
    ])
    expect(positionsHeaderKeys(wrapper)).toEqual(seedVisible)
    expect(headerWidthOf(wrapper, 'date')).toBe('180px')
    expect(headerWidthOf(wrapper, 'volume')).toBe('90px')
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBe(rawBefore)

    // 按总持仓升序：只改行序；表头列顺序 / 每列宽度 / 列状态存储原样不动
    await clickSort(wrapper, 'volume')
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|ag2601|Long', 'acc_b|rb2601|Long', 'acc_a|cu2601|Long',
    ])
    expect(positionsHeaderKeys(wrapper)).toEqual(seedVisible)
    expect(headerWidthOf(wrapper, 'date')).toBe('180px')
    expect(headerWidthOf(wrapper, 'volume')).toBe('90px')
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBe(rawBefore)

    // 取消排序：回默认行序；列状态仍不被排序触碰
    await clickSort(wrapper, 'volume')
    await clickSort(wrapper, 'volume')
    expect(rowKeys(wrapper)).toEqual([
      'acc_a|ag2601|Long', 'acc_a|cu2601|Long', 'acc_b|rb2601|Long',
    ])
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBe(rawBefore)
    expect(Object.keys(JSON.parse(rawBefore)['trading-data:positions']).sort()).toEqual([
      'order', 'version', 'visible', 'widths',
    ])
    wrapper.unmount()
  })

  it('列定制兼容：隐藏当前排序列后排序状态保留且行序仍按该列；调整列顺序不污染排序；列状态对象无排序字段', async () => {
    const sortedOrder = ['acc_a|ag2601|Long', 'acc_b|rb2601|Long', 'acc_a|cu2601|Long']
    const wrapper = await mountSort([
      position({ account_id: 'acc_a', instrument_id: 'ag2601', volume: 2, seq: 1 }),
      position({ account_id: 'acc_a', instrument_id: 'cu2601', volume: 10, seq: 2 }),
      position({ account_id: 'acc_b', instrument_id: 'rb2601', volume: 5, seq: 3 }),
    ])
    await clickSort(wrapper, 'volume')
    expect(rowKeys(wrapper)).toEqual(sortedOrder)

    // 通过列设置隐藏当前排序列 volume：表头排序入口随列消失，但排序状态保留、行序不变
    await wrapper.get('[data-test="td-open-column-settings"]').trigger('click')
    await bodyDom().get('[data-test="td-column-visible-volume"]').trigger('change')
    await nextTick()
    expect(wrapper.find('[data-test="td-positions-sort-volume"]').exists()).toBe(false)
    expect(positionsHeaderKeys(wrapper)).not.toContain('volume')
    expect(rowKeys(wrapper)).toEqual(sortedOrder)
    expect(storedPositionsState()).toMatchObject({
      version: TABLE_COLUMN_STATE_VERSION,
      order: POSITION_KEYS,
    })
    expect(storedPositionsState()!.visible).not.toContain('volume')

    // 勾回 volume：列头排序状态（指示器 + aria-sort）恢复，行序仍按 volume
    await bodyDom().get('[data-test="td-column-visible-volume"]').trigger('change')
    await nextTick()
    expect(headerCellOf(wrapper, 'volume').getAttribute('aria-sort')).toBe('ascending')
    expect(indicatorOf(wrapper, 'volume')).toBe('▲')
    expect(rowKeys(wrapper)).toEqual(sortedOrder)

    // 调整列顺序（持仓均价上移）：不影响排序与行序
    await bodyDom().get('[data-test="td-column-up-price"]').trigger('click')
    await nextTick()
    expect(rowKeys(wrapper)).toEqual(sortedOrder)
    expect(headerCellOf(wrapper, 'volume').getAttribute('aria-sort')).toBe('ascending')
    // 列状态对象仍只有列定制四字段（排序不写列状态、不污染对象）
    const stored = storedPositionsState()!
    expect(Object.keys(stored).sort()).toEqual(['order', 'version', 'visible', 'widths'])
    expect(stored).not.toHaveProperty('sort')
    expect(stored).not.toHaveProperty('sortKey')
    await bodyDom().get('[data-test="td-column-settings-close"]').trigger('click')
    wrapper.unmount()
  })

  it('拖拽 / 重置列宽不改变排序：aria-sort、指示器与行序保持不变', async () => {
    const sortedOrder = ['acc_a|cu2601|Long', 'acc_a|ag2601|Long']
    const wrapper = await mountSort([
      position({ account_id: 'acc_a', instrument_id: 'ag2601', volume: 10, seq: 1 }),
      position({ account_id: 'acc_a', instrument_id: 'cu2601', volume: 2, seq: 2 }),
    ])
    await clickSort(wrapper, 'volume')
    expect(rowKeys(wrapper)).toEqual(sortedOrder)

    const widthBefore = Number.parseFloat(headerWidthOf(wrapper, 'date'))
    const resizer = wrapper.get('[data-test="td-positions-resize-date"]')
    resizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
    window.dispatchEvent(new MouseEvent('mousemove', { clientX: 160 }))
    await nextTick()
    window.dispatchEvent(new MouseEvent('mouseup'))
    expect(Number.parseFloat(headerWidthOf(wrapper, 'date'))).toBe(widthBefore + 60)
    expect(rowKeys(wrapper)).toEqual(sortedOrder)
    expect(headerCellOf(wrapper, 'volume').getAttribute('aria-sort')).toBe('ascending')
    expect(indicatorOf(wrapper, 'volume')).toBe('▲')

    await wrapper.get('[data-test="td-positions-resize-date"]').trigger('dblclick')
    expect(rowKeys(wrapper)).toEqual(sortedOrder)
    expect(headerCellOf(wrapper, 'volume').getAttribute('aria-sort')).toBe('ascending')
    expect(indicatorOf(wrapper, 'volume')).toBe('▲')
    wrapper.unmount()
  })
})
