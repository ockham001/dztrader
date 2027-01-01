import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { nextTick } from 'vue'
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import { DOMWrapper, mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import TransfersTab from '../TransfersTab.vue'
import { registerHandler } from '@/composables/wsClient'
import { TD_BATCH_INTERVAL_MS } from '@/stores/tdTrades'
import { useTdOrdersStore } from '@/stores/tdOrders'
import { useTdTradesStore } from '@/stores/tdTrades'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { useAuthStore } from '@/stores/auth'
import { useToastStore } from '@/stores/toast'
import { installClipboardStub, restoreClipboard } from '@/test-utils/clipboard'
import { installDownloadStub, readCsvBlob } from './exportTestHelpers'
import type { DownloadStub } from './exportTestHelpers'
import { createStyleRuleBody } from './styleRuleBody'
import { installViewport } from '@/test-utils/viewportStub'
import {
  TABLE_COLUMN_STATE_STORAGE_KEY,
  TABLE_COLUMN_STATE_VERSION,
} from '@/composables/useTableColumnState'
import { TD_RETRY_BASE_DELAY_MS } from '@/composables/tdListStore'
import { tdTransferSerialRowKey } from '@/composables/tdTransferSerialView'
import { tdApi } from '@/api/td'
import { userPreferencesApi } from '@/api/preferences'
import type { TdHistoryAccountEntry } from '@/api/td'
import type {
  TdOrderRow,
  TdTradeRow,
  TdTransferSerialRow,
  TdTransfersResponse,
} from '@/types/api'

vi.mock('@/api/td', () => ({
  tdApi: { getTransfers: vi.fn(), getOrders: vi.fn(), getTrades: vi.fn() },
}))
// #1370：行排序只存本机（不写远端偏好）；登录用户下列状态同步适配器会订阅偏好端点，
// 这里顶掉它，避免用例触发真实 fetch（行排序用例不关心列状态远端同步）。
vi.mock('@/api/preferences', () => ({
  userPreferencesApi: { get: vi.fn(), put: vi.fn() },
}))
// 「不注册任何 WS handler」：mock 掉 WS 注册入口（挂载/交互全程若调用即被捕获）
vi.mock('@/composables/wsClient', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/composables/wsClient')>()
  return { ...actual, registerHandler: vi.fn() }
})

// 虚拟滚动容器：与 TradesTab.spec.ts 同一口径（全量渲染 + 暴露 scrollToItem + update 事件触发按钮）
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
        <div v-for="(item, index) in items" :key="index" class="stub-row">
          <slot :item="item" :index="index" />
        </div>
      </div>`,
  },
}))

const SELECTED_DAY = '20261009'

/** 页面下发的最小 props（与 TradingDataView 实际传入同形） */
function meta(overrides: Partial<TdHistoryAccountEntry> = {}): TdHistoryAccountEntry {
  return { account_id: 'acc_a', account_name: '', deleted: false, ...overrides }
}

function props(overrides: Record<string, unknown> = {}) {
  return {
    date: SELECTED_DAY,
    accountOptions: ['acc_a', 'acc_b'],
    accountMeta: [meta(), meta({ account_id: 'acc_b' })],
    ...overrides,
  }
}

function transfer(overrides: Partial<TdTransferSerialRow> = {}): TdTransferSerialRow {
  const plateSerial = overrides.ext?.plate_serial ?? 1001
  return {
    account_id: 'acc_a',
    date: SELECTED_DAY,
    time: 34200,
    direction: 'in',
    amount: 1234567.89,
    status: 'valid',
    ext: {
      trade_code: '202001',
      bank_account: '6222020200112233',
      plate_serial: plateSerial,
      bank_serial: 'B-1001',
      future_serial: 2002,
      error_msg: '银行返回错误',
      currency_id: 'CNY',
    },
    ...overrides,
  }
}

function listResponse(
  items: TdTransferSerialRow[],
  overrides: Partial<TdTransfersResponse> = {},
): TdTransfersResponse {
  return {
    available: true,
    trading_day: SELECTED_DAY,
    online_accounts: ['acc_a'],
    items,
    next_cursor: null,
    ...overrides,
  } as TdTransfersResponse
}

const LIST_PROPS = props()

const HEADER_LABELS = [
  '时间', '账户名称', '账户 ID', '方向', '金额', '状态',
  '银行账号', '平台流水号', '银行流水号', '期货流水号', '错误信息', '交易码', '币种',
]

function headerLabels(wrapper: ReturnType<typeof mount>): string[] {
  return wrapper.findAll('[data-test="td-transfers-header"] .td-transfer__col--head')
    .map(cell => cell.text())
}

function headerColumnKeys(wrapper: ReturnType<typeof mount>): string[] {
  return wrapper.findAll('.td-transfers__header [data-test^="td-transfers-resize-"]')
    .map(handle => (handle.attributes('data-test') ?? '').replace('td-transfers-resize-', ''))
}

function dialogColumnKeys(): string[] {
  return bodyDom().findAll('[data-test^="td-column-row-"]')
    .map(rowEl => (rowEl.attributes('data-test') ?? '').replace('td-column-row-', ''))
}

async function mountLoaded(): Promise<ReturnType<typeof mount>> {
  vi.mocked(tdApi.getTransfers).mockResolvedValue(listResponse([
    transfer({ ext: { ...transfer().ext, plate_serial: 1 } }),
    transfer({ ext: { ...transfer().ext, plate_serial: 2 } }),
  ]))
  const wrapper = mount(TransfersTab, { props: LIST_PROPS })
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

describe('TransfersTab 历史直查渲染与交互（#935，契约 rest §2.9.20）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.useFakeTimers()
    vi.resetAllMocks()
    scrollToItem.mockClear()
    localStorage.clear()
    installViewport(1024)
  })
  afterEach(() => {
    vi.useRealTimers()
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  it('挂载时按历史作用域（date + 历史账户集）拉转账流水并渲染列；不显示交易日/日期列', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValue(listResponse([transfer()]))
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await flushPromises()

    expect(tdApi.getTransfers).toHaveBeenCalledWith({
      limit: 200,
      date: SELECTED_DAY,
      accounts: undefined,
    })
    expect(tdApi.getOrders).not.toHaveBeenCalled()
    expect(tdApi.getTrades).not.toHaveBeenCalled()
    expect(wrapper.findAll('.stub-row')).toHaveLength(1)

    // 列：公共字段 + 常见 CTP 明细；不含交易日/日期列（交易日由页面顶部选择器表达）
    expect(headerLabels(wrapper)).toEqual(HEADER_LABELS)
    expect(headerLabels(wrapper)).not.toContain('日期')
    expect(headerLabels(wrapper)).not.toContain('交易日')
    expect(wrapper.find('.td-transfer__col--date').exists()).toBe(false)
    expect(wrapper.text()).not.toContain('交易日 2026-10-09')

    const text = wrapper.text()
    expect(wrapper.find('.stub-row .td-transfer__col--time').text()).toBe('09:30:00')
    expect(wrapper.find('.stub-row .td-transfer__col--account').text()).toBe('acc_a')
    expect(wrapper.find('.stub-row .td-transfer__col--account-id').text()).toBe('acc_a')
    expect(wrapper.find('.stub-row .td-transfer__col--direction').text()).toBe('入金')
    expect(wrapper.find('.stub-row .td-transfer__col--amount').text()).toBe('1,234,567.89')
    expect(wrapper.find('.stub-row .td-transfer__col--status').text()).toBe('有效')
    expect(wrapper.find('.stub-row .td-transfer__col--bank-account').text()).toBe('6222020200112233')
    expect(wrapper.find('.stub-row .td-transfer__col--plate-serial').text()).toBe('1001')
    expect(wrapper.find('.stub-row .td-transfer__col--bank-serial').text()).toBe('B-1001')
    expect(wrapper.find('.stub-row .td-transfer__col--future-serial').text()).toBe('2002')
    expect(wrapper.find('.stub-row .td-transfer__col--error-msg').text()).toBe('银行返回错误')
    expect(wrapper.find('.stub-row .td-transfer__col--trade-code').text()).toBe('202001')
    expect(wrapper.find('.stub-row .td-transfer__col--currency').text()).toBe('CNY')
    expect(text).toContain('6222020200112233')
    wrapper.unmount()
  })

  it('行 key 用 tdTransferSerialRowKey（与弹窗当日流水同一展示 key）', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValue(listResponse([transfer()]))
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await flushPromises()

    const keyField = wrapper.findComponent({ name: 'RecycleScroller' }).props('keyField') as
      (row: TdTransferSerialRow) => string
    const sample = transfer({ account_id: 'acc_x', time: 1 })
    expect(keyField(sample)).toBe(tdTransferSerialRowKey(sample))
    expect(keyField(sample)).toBe('acc_x|20261009|202001|1001|B-1001|2002')
    wrapper.unmount()
  })

  it('列渲染：时间 -1 → —、未知方向/状态、ext 缺失/0 值、金额与密码字段不外泄', async () => {
    const withSecrets = transfer({
      time: -1,
      direction: 'unknown',
      status: 'unconfirmed',
      amount: 0,
      ext: {
        plate_serial: 0,
        future_serial: 0,
        bank_password: 'secret-bank-password',
        future_password: 'secret-future-password',
      },
    })
    vi.mocked(tdApi.getTransfers).mockResolvedValue(listResponse([
      withSecrets,
      transfer({ direction: 'out', status: 'reversed', ext: {} }),
    ]))
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await flushPromises()

    const rows = wrapper.findAll('.stub-row')
    expect(rows).toHaveLength(2)
    const first = rows[0]!
    expect(first.find('.td-transfer__col--time').text()).toBe('—')
    expect(first.find('.td-transfer__col--direction').text()).toBe('未知')
    expect(first.find('.td-transfer__col--status').text()).toBe('未确认')
    expect(first.find('.td-transfer__col--amount').text()).toBe('0.00')
    // 缺失键 → 占位；数字 0 是合法流水号，不显示占位
    expect(first.find('.td-transfer__col--bank-account').text()).toBe('—')
    expect(first.find('.td-transfer__col--plate-serial').text()).toBe('0')
    expect(first.find('.td-transfer__col--bank-serial').text()).toBe('—')
    expect(first.find('.td-transfer__col--future-serial').text()).toBe('0')
    expect(first.find('.td-transfer__col--error-msg').text()).toBe('—')
    expect(first.find('.td-transfer__col--trade-code').text()).toBe('—')
    expect(first.find('.td-transfer__col--currency').text()).toBe('—')

    const second = rows[1]!
    expect(second.find('.td-transfer__col--direction').text()).toBe('出金')
    expect(second.find('.td-transfer__col--status').text()).toBe('已冲正')
    expect(second.find('.td-transfer__col--bank-account').text()).toBe('—')

    // 界面绝不含任何密码字段
    const html = wrapper.html()
    expect(html).not.toContain('secret-bank-password')
    expect(html).not.toContain('secret-future-password')
    expect(html).not.toContain('password')
    wrapper.unmount()
  })

  it('账户名称单元格复用共享详情入口（TdAccountCell + TdAccountDetailDialog）', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValue(listResponse([transfer()]))
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await flushPromises()

    const nameCell = wrapper.get('.stub-row .td-transfer__col--account')
    expect(nameCell.element.tagName).toBe('BUTTON')
    expect(nameCell.attributes('aria-label')).toBe('查看账户 acc_a 的账户 ID')
    await nameCell.trigger('click')
    expect(bodyDom().get('[data-test="td-account-detail-name"]').text()).toBe('acc_a')
    expect(bodyDom().get('[data-test="td-account-detail-id"]').text()).toBe('acc_a')
    wrapper.unmount()
  })

  it('账户名称按 tdAccounts.displayName 口径（注册表改名即时生效）', async () => {
    useTdAccountsStore().applyTdConfig('dztd_ctp', {
      qry_min_interval_ms: 1100,
      accounts: [{ account_id: 'acc_a', account_name: '主账户', enabled: true, ext: { broker_id: '9999', password: '****' } }],
      ext: {},
    })
    vi.mocked(tdApi.getTransfers).mockResolvedValue(listResponse([transfer()]))
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await flushPromises()

    expect(wrapper.find('.stub-row .td-transfer__col--account').text()).toBe('主账户')
    expect(wrapper.find('.stub-row .td-transfer__col--account-id').text()).toBe('acc_a')
    wrapper.unmount()
  })

  it('首屏加载中显示加载态，不抢先显示空态；空响应后显示空态', async () => {
    let resolveRequest: (value: TdTransfersResponse) => void = () => {}
    vi.mocked(tdApi.getTransfers).mockReturnValue(new Promise((resolve) => {
      resolveRequest = resolve
    }))
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await nextTick()

    expect(wrapper.text()).toContain('加载中')
    expect(wrapper.find('[data-test="td-transfers-empty"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-degraded-banner"]').exists()).toBe(false)

    resolveRequest(listResponse([]))
    await flushPromises()
    const empty = wrapper.find('[data-test="td-transfers-empty"]')
    expect(empty.exists()).toBe(true)
    expect(empty.text()).toContain('该交易日暂无转账流水')
    expect(empty.attributes('role')).toBe('status')
    wrapper.unmount()
  })

  it('无历史账户 → 「暂无历史账户」空态', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValue(
      listResponse([], { trading_day: null, online_accounts: [] }))
    const wrapper = mount(TransfersTab, { props: props({ accountOptions: [], accountMeta: [] }) })
    await flushPromises()

    const empty = wrapper.find('[data-test="td-transfers-empty"]')
    expect(empty.text()).toContain('暂无历史账户')
    wrapper.unmount()
  })

  it('请求失败：role=alert 错误条、不显示空态/降级；手动刷新重试成功', async () => {
    vi.mocked(tdApi.getTransfers).mockRejectedValueOnce(new Error('network down'))
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await flushPromises()

    const error = wrapper.find('[data-test="td-transfers-error"]')
    expect(error.exists()).toBe(true)
    expect(error.attributes('role')).toBe('alert')
    expect(error.text()).toContain('network down')
    expect(wrapper.find('[data-test="td-transfers-empty"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-degraded-banner"]').exists()).toBe(false)

    vi.mocked(tdApi.getTransfers).mockResolvedValueOnce(listResponse([transfer()]))
    await wrapper.find('[data-test="td-transfers-refresh"]').trigger('click')
    await flushPromises()

    expect(tdApi.getTransfers).toHaveBeenCalledTimes(2)
    expect(wrapper.find('[data-test="td-transfers-error"]').exists()).toBe(false)
    expect(wrapper.findAll('.stub-row')).toHaveLength(1)
    wrapper.unmount()
  })

  it('降级（available:false）：统一降级条、不显示空态/错误、不伪造空表；自动退避重试恢复', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValueOnce({ available: false, reason: 'busy' })
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await flushPromises()

    const banner = wrapper.find('[data-test="td-degraded-banner"]')
    expect(banner.exists()).toBe(true)
    expect(banner.attributes('role')).toBe('status')
    expect(banner.text()).toContain('交易数据暂不可用')
    expect(banner.text()).toContain('交易库繁忙')
    expect(wrapper.findAll('.stub-row')).toHaveLength(0)
    expect(wrapper.find('[data-test="td-transfers-empty"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-transfers-error"]').exists()).toBe(false)

    vi.mocked(tdApi.getTransfers).mockResolvedValueOnce(listResponse([transfer()]))
    await vi.advanceTimersByTimeAsync(TD_RETRY_BASE_DELAY_MS)
    await flushPromises()

    expect(tdApi.getTransfers).toHaveBeenCalledTimes(2)
    expect(wrapper.find('[data-test="td-degraded-banner"]').exists()).toBe(false)
    expect(wrapper.findAll('.stub-row')).toHaveLength(1)
    wrapper.unmount()
  })

  it('滚动接近底部按游标预取下一页并追加行；翻页在途不重复请求', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValueOnce(
      listResponse([transfer({ ext: { ...transfer().ext, plate_serial: 1 } })], { next_cursor: 'c1' }))
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await flushPromises()
    expect(tdApi.getTransfers).toHaveBeenCalledTimes(1)

    let resolveSecond: (value: TdTransfersResponse) => void = () => {}
    vi.mocked(tdApi.getTransfers).mockReturnValueOnce(new Promise((resolve) => {
      resolveSecond = resolve
    }))
    await wrapper.find('[data-test="stub-scroll-end"]').trigger('click')
    await wrapper.find('[data-test="stub-scroll-end"]').trigger('click')
    await nextTick()

    expect(tdApi.getTransfers).toHaveBeenCalledTimes(2)
    expect(tdApi.getTransfers).toHaveBeenLastCalledWith({
      limit: 200,
      cursor: 'c1',
      date: SELECTED_DAY,
      accounts: undefined,
    })

    resolveSecond(listResponse([transfer({ ext: { ...transfer().ext, plate_serial: 2 } })]))
    await flushPromises()
    expect(wrapper.findAll('.stub-row')).toHaveLength(2)
    wrapper.unmount()
  })

  it('切换交易日（props.date 变化）→ 丢弃旧游标从首页重拉', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValueOnce(
      listResponse([transfer()], { next_cursor: 'c1' }))
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await flushPromises()

    vi.mocked(tdApi.getTransfers).mockResolvedValueOnce(
      listResponse([transfer({ date: '20261008', time: 32400 })]))
    await wrapper.setProps({ date: '20261008' })
    await flushPromises()

    const calls = vi.mocked(tdApi.getTransfers).mock.calls
    const lastQuery = calls[calls.length - 1]![0] as Record<string, unknown>
    expect(lastQuery).toEqual({ limit: 200, date: '20261008', accounts: undefined })
    expect('cursor' in lastQuery).toBe(false)
    expect(wrapper.findAll('.stub-row')).toHaveLength(1)
    wrapper.unmount()
  })

  it('账户筛选：含已删除徽标，切换后丢弃游标重拉首页；全选恢复缺省参数', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValueOnce(
      listResponse([transfer()], { next_cursor: 'c1' }))
    const wrapper = mount(TransfersTab, {
      props: props({
        accountOptions: ['acc_a', 'acc_gone'],
        accountMeta: [
          meta({ account_id: 'acc_a' }),
          meta({ account_id: 'acc_gone', account_name: '', deleted: true }),
        ],
      }),
    })
    await flushPromises()

    const toggle = wrapper.get('[aria-controls="td-transfers-account-filter"]')
    expect(toggle.attributes('aria-expanded')).toBe('false')
    await toggle.trigger('click')
    expect(toggle.attributes('aria-expanded')).toBe('true')

    const labels = wrapper.findAll('.td-transfers__filter-label')
    expect(labels).toHaveLength(2)
    expect(labels[1]!.text()).toContain('acc_gone')
    expect(labels[1]!.text()).toContain('已删除')
    expect(labels[1]!.find('[data-test="td-account-deleted-badge"]').exists()).toBe(true)
    expect(labels[0]!.find('[data-test="td-account-deleted-badge"]').exists()).toBe(false)
    const boxes = wrapper.findAll('[data-test="td-transfers-account-filter"] input[type="checkbox"]')
    expect(boxes[1]!.attributes('aria-label')).toBe('筛选账户 acc_gone（已删除）')

    vi.mocked(tdApi.getTransfers).mockResolvedValueOnce(
      listResponse([transfer({ account_id: 'acc_gone' })]))
    await boxes[0]!.trigger('change')
    await flushPromises()

    const calls = vi.mocked(tdApi.getTransfers).mock.calls
    const lastQuery = calls[calls.length - 1]![0] as Record<string, unknown>
    expect(lastQuery).toEqual({ limit: 200, date: SELECTED_DAY, accounts: ['acc_gone'] })
    expect('cursor' in lastQuery).toBe(false)
    expect(wrapper.text()).toContain('账户 1/2')

    // 「全选」恢复缺省语义（不传 accounts）
    vi.mocked(tdApi.getTransfers).mockResolvedValueOnce(listResponse([transfer()]))
    await wrapper.get('.td-transfers__filter-head button').trigger('click')
    await flushPromises()
    expect(tdApi.getTransfers).toHaveBeenLastCalledWith({
      limit: 200,
      date: SELECTED_DAY,
      accounts: undefined,
    })
    wrapper.unmount()
  })

  it('不允许取消最后一个账户（唯一生效账户时复选框禁用且不触发重拉）', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValue(listResponse([transfer()]))
    const wrapper = mount(TransfersTab, {
      props: props({ accountOptions: ['acc_a'], accountMeta: [meta()] }),
    })
    await flushPromises()
    await wrapper.find('[aria-controls="td-transfers-account-filter"]').trigger('click')

    const box = wrapper.find('[data-test="td-transfers-account-filter"] input[type="checkbox"]')
    expect((box.element as HTMLInputElement).disabled).toBe(true)
    await box.trigger('change')
    await flushPromises()
    expect(tdApi.getTransfers).toHaveBeenCalledTimes(1)
    wrapper.unmount()
  })
})

describe('TransfersTab · WS 隔离（#935：不注册/不消费 WS，纯 REST 直查）', () => {
  beforeEach(() => {
    vi.useFakeTimers()
    vi.resetAllMocks()
    localStorage.clear()
    installViewport(1024)
  })
  afterEach(() => {
    vi.useRealTimers()
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  it('不实例化任何实时 store；挂载、刷新与筛选全程不调用 registerHandler', async () => {
    const pinia = createPinia()
    setActivePinia(pinia)
    vi.mocked(registerHandler).mockClear()
    vi.mocked(tdApi.getTransfers).mockResolvedValue(listResponse([transfer()]))
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await flushPromises()

    // 实时 store（委托/成交）未被实例化（setup store 创建后会登记进 pinia.state）
    expect(pinia.state.value).not.toHaveProperty('tdOrders')
    expect(pinia.state.value).not.toHaveProperty('tdTrades')
    // 挂载、刷新、账户筛选均不得注册任何 WS handler（纯 REST 直查）
    await wrapper.get('[data-test="td-transfers-refresh"]').trigger('click')
    await flushPromises()
    await wrapper.get('[data-test="td-transfers-filter-toggle"]').trigger('click')
    const boxes = wrapper.findAll('[data-test="td-transfers-account-filter"] input[type="checkbox"]')
    expect(boxes.length).toBeGreaterThan(1)
    await boxes[0]!.trigger('change')
    await flushPromises()
    expect(registerHandler).not.toHaveBeenCalled()
    wrapper.unmount()
  })

  it('实时 store 收到 td_order_report / td_trade_report 不影响本 tab 行与请求数', async () => {
    const pinia = createPinia()
    setActivePinia(pinia)
    vi.mocked(tdApi.getTransfers).mockResolvedValue(listResponse([transfer()]))
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await flushPromises()

    // 模拟 wsHandlers 把实时事件投给实时 store（与仪表盘同一条链路）
    const orders = useTdOrdersStore()
    orders.applyOrderEvent(orderRow({ order_id: 2, seq: 2 }))
    const trades = useTdTradesStore()
    trades.applyTradeEvent(tradeRow({ trade_id: 't2', seq: 2, sort_key: 'k-t2' }))
    await vi.advanceTimersByTimeAsync(TD_BATCH_INTERVAL_MS)
    await nextTick()

    // 实时 store（仪表盘口径）收到；本 tab 的行与请求数不变
    expect(orders.rows).toHaveLength(1)
    expect(trades.rows).toHaveLength(1)
    expect(tdApi.getTransfers).toHaveBeenCalledTimes(1)
    expect(wrapper.findAll('.stub-row')).toHaveLength(1)
    expect(wrapper.find('[data-test="td-new-rows-bubble"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('卸载时清理重试定时器（离开页面后不再请求）', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValue({ available: false, reason: 'busy' })
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await flushPromises()
    expect(tdApi.getTransfers).toHaveBeenCalledTimes(1)

    wrapper.unmount()
    await vi.advanceTimersByTimeAsync(60_000)
    expect(tdApi.getTransfers).toHaveBeenCalledTimes(1)
  })
})

// ===== 导出 / 复制（复用 tableExport 唯一实现）=====
describe('TransfersTab · 导出与复制', () => {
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
    restoreClipboard()
    vi.useRealTimers()
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  it('导出 CSV：按游标拉全量（limit=1000）、全列白名单表头/行、文件名正确、不含密码字段', async () => {
    vi.useRealTimers()
    download = installDownloadStub()
    useTdAccountsStore().applyTdConfig('dztd_ctp', {
      qry_min_interval_ms: 1100,
      accounts: [{ account_id: 'acc_a', account_name: '主账户', enabled: true, ext: { broker_id: '9999', password: '****' } }],
      ext: {},
    })
    const secretRow = transfer({
      ext: {
        ...transfer().ext,
        password: 'secret-password',
        bank_password: 'secret-bank-password',
        future_password: 'secret-future-password',
      },
    })
    vi.mocked(tdApi.getTransfers).mockImplementation(async (query = {}) => {
      if (query.limit !== 1000) return listResponse([secretRow])
      if (query.cursor === undefined) {
        return listResponse(
          [secretRow, transfer({ ext: { ...transfer().ext, plate_serial: 2 } })],
          { next_cursor: 'c1' },
        )
      }
      return listResponse([transfer({ ext: { ...transfer().ext, plate_serial: 3 } })])
    })
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await flushPromises()
    await wrapper.find('[data-test="td-export-start"]').trigger('click')
    await flushPromises()

    const exportQueries = vi.mocked(tdApi.getTransfers).mock.calls
      .map(call => call[0])
      .filter(query => query?.limit === 1000)
    expect(exportQueries).toEqual([
      { limit: 1000, date: SELECTED_DAY, accounts: undefined },
      { limit: 1000, cursor: 'c1', date: SELECTED_DAY, accounts: undefined },
    ])
    expect(download.blobs).toHaveLength(1)
    expect(download.filename()).toMatch(/^转账流水-20261009-\d{8}-\d{6}\.csv$/)
    const csv = await readCsvBlob(download.blobs[0]!)
    const csvLabels = csv.replace(/^\uFEFF/, '').split('\r\n')[0]!.split(',')
    expect(csvLabels).toEqual(headerLabels(wrapper))
    expect(csvLabels).toEqual(HEADER_LABELS)
    expect(csvLabels).toHaveLength(13)
    expect(csvLabels).not.toContain('日期')
    expect(csv.split('\r\n').filter(Boolean)).toHaveLength(4)
    expect(csv).toContain('主账户,acc_a')
    expect(csv).toContain('09:30:00')
    expect(csv).toContain('入金')
    expect(csv).toContain('1,234,567.89')
    expect(csv).toContain('6222020200112233')
    // 界面/导出绝不含任何密码字段（导出列为显式白名单，不整包导出 ext）
    expect(csv).not.toContain('secret-password')
    expect(csv).not.toContain('secret-bank-password')
    expect(csv).not.toContain('secret-future-password')
    expect(csv).not.toContain('password')
    expect(wrapper.get('[data-test="td-export-result"]').text()).toBe('已导出 3 行')
    wrapper.unmount()
  })

  it('导出范围跟随当前账户筛选（accounts 参数 = 生效筛选）', async () => {
    vi.useRealTimers()
    download = installDownloadStub()
    vi.mocked(tdApi.getTransfers).mockImplementation(async (query = {}) => {
      if (query.limit === 1000) return listResponse([transfer({ account_id: 'acc_b' })])
      return listResponse([transfer()])
    })
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await flushPromises()
    await wrapper.find('[aria-controls="td-transfers-account-filter"]').trigger('click')
    const boxes = wrapper.findAll('[data-test="td-transfers-account-filter"] input[type="checkbox"]')
    await boxes[0]!.trigger('change')
    await flushPromises()

    await wrapper.find('[data-test="td-export-start"]').trigger('click')
    await flushPromises()
    expect(tdApi.getTransfers).toHaveBeenLastCalledWith({
      limit: 1000,
      date: SELECTED_DAY,
      accounts: ['acc_b'],
    })
    wrapper.unmount()
  })

  it('导出失败可见且不说成成功（降级路径）', async () => {
    vi.useRealTimers()
    download = installDownloadStub()
    vi.mocked(tdApi.getTransfers).mockImplementation(async (query = {}) => {
      if (query.limit === 1000) return { available: false, reason: 'busy' }
      return listResponse([transfer()])
    })
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await flushPromises()
    await wrapper.find('[data-test="td-export-start"]').trigger('click')
    await flushPromises()

    const error = wrapper.get('[data-test="td-export-error"]')
    expect(error.text()).toBe('导出失败：交易库繁忙')
    expect(error.attributes('role')).toBe('alert')
    expect(useToastStore().items.map(item => item.message)).toContain('导出失败：交易库繁忙')
    expect(wrapper.find('[data-test="td-export-result"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('复制选中行：无选中禁用；选中后输出带中文表头的 TSV（不含密码字段）', async () => {
    const writeText = vi.fn(async (_text: string) => true)
    installClipboardStub({ writeText })
    const secretRow = transfer({
      ext: {
        ...transfer().ext,
        password: 'secret-password',
        bank_password: 'secret-bank-password',
      },
    })
    vi.mocked(tdApi.getTransfers).mockResolvedValue(listResponse([secretRow]))
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await flushPromises()

    const copyButton = () => wrapper.get('[data-test="td-copy-selected"]')
    expect(copyButton().attributes('disabled')).toBeDefined()
    const boxes = wrapper.findAll('[data-test="td-transfer-select"]')
    expect(boxes).toHaveLength(1)

    await boxes[0]!.trigger('change')
    expect(copyButton().attributes('disabled')).toBeUndefined()
    expect(copyButton().text()).toContain('1')
    await copyButton().trigger('click')
    await flushPromises()

    expect(writeText).toHaveBeenCalledTimes(1)
    const text = writeText.mock.calls[0]![0] as string
    expect(text.split('\r\n')[0]).toBe(HEADER_LABELS.join('\t'))
    expect(text.split('\r\n')).toHaveLength(2)
    expect(text).toContain('acc_a')
    expect(text).toContain('入金')
    expect(text).not.toContain('secret-password')
    expect(text).not.toContain('secret-bank-password')
    expect(wrapper.get('[data-test="td-export-result"]').text()).toBe('已复制 1 行')
    wrapper.unmount()
  })

  it('表头复选框全选已加载行 / 再点取消全选', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValue(listResponse([
      transfer({ ext: { ...transfer().ext, plate_serial: 1 } }),
      transfer({ ext: { ...transfer().ext, plate_serial: 2 } }),
    ]))
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await flushPromises()
    const selectAll = () => wrapper.get('[data-test="td-transfers-select-all"]')
    const checkedCount = () => wrapper
      .findAll('[data-test="td-transfer-select"]')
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

// ===== 列状态（复用 useTableColumnState + TdColumnSettingsDialog，页面标识 trading-data:transfers）=====
describe('TransfersTab · 列设置与列宽持久化', () => {
  const DEFAULT_KEYS = [
    'time', 'account', 'accountId', 'direction', 'amount', 'status',
    'bankAccount', 'plateSerial', 'bankSerial', 'futureSerial', 'errorMsg', 'tradeCode', 'currency',
  ]

  beforeEach(() => {
    setActivePinia(createPinia())
    vi.useFakeTimers()
    vi.resetAllMocks()
    localStorage.clear()
    installViewport(1024)
  })
  afterEach(() => {
    vi.useRealTimers()
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  function storedTransfersState(): Record<string, unknown> {
    return JSON.parse(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}')['trading-data:transfers']
  }

  it('窄屏（<768）与宽屏一致渲染账户 ID 列（不再声明 hiddenBelow）', async () => {
    // 宽屏（1024）
    const wide = await mountLoaded()
    expect(wide.find('.td-transfers__header .td-transfer__col--account-id').exists()).toBe(true)
    const wideCell = wide.find('.stub-row .td-transfer__col--account-id').element as HTMLElement
    expect(wideCell.style.display).not.toBe('none')
    const wideKeys = headerColumnKeys(wide)
    expect(wideKeys).toHaveLength(13)
    wide.unmount()

    // 窄屏（500）：#1233 起五表账户 ID 列不再声明 hiddenBelow，任何宽度都渲染账户名称 + 账户 ID 两列，
    // 表头列数 / 顺序与宽屏一致
    installViewport(500)
    const narrow = await mountLoaded()
    expect(narrow.find('.td-transfers__header .td-transfer__col--account-id').exists()).toBe(true)
    expect(narrow.find('.td-transfers__header .td-transfer__col--account').exists()).toBe(true)
    const idCell = narrow.find('.stub-row .td-transfer__col--account-id').element as HTMLElement
    expect(idCell.textContent).toBe('acc_a')
    expect(idCell.style.display).not.toBe('none')
    const nameCell = narrow.find('.stub-row .td-transfer__col--account').element as HTMLElement
    expect(nameCell.style.display).not.toBe('none')
    // 表头列数与顺序和宽屏完全一致（账户名称、账户 ID 都在）
    expect(headerColumnKeys(narrow)).toEqual(wideKeys)
    expect(headerColumnKeys(narrow)).toContain('account')
    expect(headerColumnKeys(narrow)).toContain('accountId')
    narrow.unmount()
  })

  it('列设置打开：面板行 = 生效顺序的全部列；取消勾选一列立即隐藏，写入 trading-data:transfers', async () => {
    const wrapper = await mountLoaded()
    expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)

    await wrapper.get('[data-test="td-open-column-settings"]').trigger('click')
    expect(bodyDom().get('.ds-dialog__title').text()).toBe('列设置')
    expect(dialogColumnKeys()).toEqual(DEFAULT_KEYS)
    expect(bodyDom().findAll('[data-test^="td-column-row-"]')).toHaveLength(13)
    expect(dialogColumnKeys()).toEqual(headerColumnKeys(wrapper))

    await bodyDom().get('[data-test="td-column-visible-time"]').trigger('change')
    await nextTick()
    expect(wrapper.find('.td-transfers__header .td-transfer__col--time').exists()).toBe(false)
    const timeCell = wrapper.find('.stub-row .td-transfer__col--time').element as HTMLElement
    expect(timeCell.style.display).toBe('none')
    expect(bodyDom().find('[data-test="td-column-row-time"]').exists()).toBe(true)
    expect(storedTransfersState()).toMatchObject({
      version: TABLE_COLUMN_STATE_VERSION,
      order: DEFAULT_KEYS,
    })
    expect(storedTransfersState().visible as string[]).not.toContain('time')

    await bodyDom().get('[data-test="td-column-visible-time"]').trigger('change')
    await nextTick()
    expect(wrapper.find('.td-transfers__header .td-transfer__col--time').exists()).toBe(true)
    wrapper.unmount()
  })

  it('上移一列：表头顺序与面板顺序同步（隐藏列也参与排序）', async () => {
    const wrapper = await mountLoaded()
    await wrapper.get('[data-test="td-open-column-settings"]').trigger('click')
    await bodyDom().get('[data-test="td-column-up-amount"]').trigger('click')
    await nextTick()

    const expected = [
      'time', 'account', 'accountId', 'amount', 'direction', 'status',
      'bankAccount', 'plateSerial', 'bankSerial', 'futureSerial', 'errorMsg', 'tradeCode', 'currency',
    ]
    expect(dialogColumnKeys()).toEqual(expected)
    expect(headerColumnKeys(wrapper)).toEqual(expected)
    wrapper.unmount()
  })

  it('列宽键盘微调（ArrowRight）持久化到 trading-data:transfers，重挂载后保持', async () => {
    const wrapper = await mountLoaded()
    const timeHeader = () => wrapper.find('.td-transfers__header .td-transfer__col--time')
    const startWidth = Number.parseFloat((timeHeader().element as HTMLElement).style.width)

    await wrapper.get('[data-test="td-transfers-resize-time"]').trigger('keydown', { key: 'ArrowRight' })
    await nextTick()
    const nextWidth = Number.parseFloat((timeHeader().element as HTMLElement).style.width)
    expect(nextWidth).toBeGreaterThan(startWidth)
    expect(JSON.parse(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}'))
      .toMatchObject({ 'trading-data:transfers': { widths: { time: nextWidth } } })
    wrapper.unmount()

    const refreshed = await mountLoaded()
    const restored = Number.parseFloat(
      (refreshed.find('.td-transfers__header .td-transfer__col--time').element as HTMLElement).style.width)
    expect(restored).toBe(nextWidth)
    refreshed.unmount()
  })

  it('表头列宽分隔条具备 role=separator / tabindex / aria 属性', async () => {
    const wrapper = await mountLoaded()
    const resizer = wrapper.get('[data-test="td-transfers-resize-amount"]')
    expect(resizer.attributes('role')).toBe('separator')
    expect(resizer.attributes('tabindex')).toBe('0')
    expect(resizer.attributes('aria-label')).toBe('调整 金额 列宽，双击恢复自动列宽')
    expect(resizer.attributes('aria-valuenow')).toBeTruthy()
    expect(resizer.attributes('aria-valuemin')).toBeTruthy()
    expect(resizer.attributes('aria-valuemax')).toBeTruthy()
    wrapper.unmount()
  })
})

// ===== 共享列宽引擎（按已加载行内容测宽 / 夹 64–640 / 超 640 省略 + title / 双击重置 / 选择列固定 24px）=====

/** TransfersTab.vue 源码：scoped style 在 jsdom 里不注入，选择列固定宽只能做规则文本断言 */
const transfersTabSource = readFileSync(
  join(dirname(fileURLToPath(import.meta.url)), '..', 'TransfersTab.vue'),
  'utf8',
)

/** 取 TransfersTab.vue scoped style 里某选择器的规则体（选择器按整行字面量匹配） */
const styleRuleBody = createStyleRuleBody(transfersTabSource, 'TransfersTab.vue')

describe('TransfersTab · 列宽引擎接入', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.useFakeTimers()
    vi.resetAllMocks()
    localStorage.clear()
    installViewport(1024)
  })
  afterEach(() => {
    vi.useRealTimers()
    vi.unstubAllGlobals()
    localStorage.clear()
  })

  function storedTransfersState(): Record<string, unknown> {
    return JSON.parse(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY) ?? '{}')['trading-data:transfers']
  }

  function headerWidth(wrapper: ReturnType<typeof mount>, key: string): string {
    return (wrapper.get(`.td-transfers__header .td-transfer__col--${key}`).element as HTMLElement).style.width
  }

  it('默认宽按已加载行内容实测：ext 40 字符 ASCII → 344px（表头与数据行同宽），未截断不给 title', async () => {
    const text40 = 'b'.repeat(40)
    vi.mocked(tdApi.getTransfers).mockResolvedValue(listResponse([
      transfer({ ext: { ...transfer().ext, error_msg: text40 } }),
    ]))
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await flushPromises()

    const header = wrapper.get('.td-transfers__header .td-transfer__col--error-msg')
    const cell = wrapper.get('.stub-row .td-transfer__col--error-msg')
    // 显示文本来自 ext.error_msg（而非表头或列类型占位）
    expect(header.text()).toBe('错误信息')
    expect(cell.text()).toBe(text40)
    // 40 字符 * 8px + 24 = 344px；表头与数据行同宽
    expect((header.element as HTMLElement).style.width).toBe('344px')
    expect((cell.element as HTMLElement).style.width).toBe('344px')
    // 未截断：不给 title；短值列（时间 / 币种）同样无多余 title
    expect(cell.attributes('title')).toBeUndefined()
    expect(wrapper.get('.stub-row .td-transfer__col--time').attributes('title')).toBeUndefined()
    expect(wrapper.get('.stub-row .td-transfer__col--currency').attributes('title')).toBeUndefined()
    wrapper.unmount()
  })

  it('超长内容夹到 640px：ext 80 字符 ASCII → 自适应宽 640px（表头与数据行同宽）', async () => {
    const text80 = 'c'.repeat(80)
    vi.mocked(tdApi.getTransfers).mockResolvedValue(listResponse([
      transfer({ ext: { ...transfer().ext, error_msg: text80 } }),
    ]))
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await flushPromises()

    expect(wrapper.get('.stub-row .td-transfer__col--error-msg').text()).toBe(text80)
    // 80 字符 * 8px + 24 = 664 → 夹到上限 640px
    expect(headerWidth(wrapper, 'error-msg')).toBe('640px')
    expect((wrapper.get('.stub-row .td-transfer__col--error-msg').element as HTMLElement).style.width)
      .toBe('640px')
    wrapper.unmount()
  })

  it('超 640px 的截断单元格挂 title 全文；短值列与账户名称列不重复挂', async () => {
    const text80 = 'e'.repeat(80)
    vi.mocked(tdApi.getTransfers).mockResolvedValue(listResponse([
      transfer({ ext: { ...transfer().ext, error_msg: text80 } }),
    ]))
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await flushPromises()

    const cell = wrapper.get('.stub-row .td-transfer__col--error-msg')
    expect(cell.text()).toBe(text80)
    expect(cell.attributes('title')).toBe(text80)

    // 短值列（时间 / 币种）未截断：不给多余 title
    expect(wrapper.get('.stub-row .td-transfer__col--time').attributes('title')).toBeUndefined()
    expect(wrapper.get('.stub-row .td-transfer__col--currency').attributes('title')).toBeUndefined()
    // 账户名称列：保留 TdAccountCell 自带 title，不由外层重复挂
    expect(wrapper.get('.stub-row .td-transfer__col--account').attributes('title'))
      .toBe('查看账户 acc_a 的账户 ID')
    wrapper.unmount()
  })

  it('双击列边界清除覆盖回到自适应值，localStorage 的 widths 清空为 {}', async () => {
    const wrapper = await mountLoaded()
    const timeHeader = () => wrapper.get('.td-transfers__header .td-transfer__col--time')
    // 自适应：时间列 max(表头 26, '09:30:00' 64) + 24 = 88px
    expect((timeHeader().element as HTMLElement).style.width).toBe('88px')

    await wrapper.get('[data-test="td-transfers-resize-time"]').trigger('keydown', { key: 'ArrowRight' })
    await nextTick()
    expect((timeHeader().element as HTMLElement).style.width).toBe('104px')
    expect(storedTransfersState().widths).toEqual({ time: 104 })

    await wrapper.get('[data-test="td-transfers-resize-time"]').trigger('dblclick')
    await nextTick()
    expect((timeHeader().element as HTMLElement).style.width).toBe('88px')
    expect(storedTransfersState().widths).toEqual({})
    wrapper.unmount()
  })

  it('用户覆盖不随新数据变化；无覆盖列随新内容重新自适应', async () => {
    const wrapper = await mountLoaded()
    // 挂载 fixture：errorMsg max(表头 52, '银行返回错误' 78) + 24 = 102px
    // bankAccount max(表头 52, 16 字符 128) + 24 = 152px
    expect(headerWidth(wrapper, 'error-msg')).toBe('102px')
    expect(headerWidth(wrapper, 'bank-account')).toBe('152px')

    // 给 errorMsg 做一次键盘覆盖（102 + 16 = 118），bankAccount 保持无覆盖
    await wrapper.get('[data-test="td-transfers-resize-errorMsg"]').trigger('keydown', { key: 'ArrowRight' })
    await nextTick()
    expect(headerWidth(wrapper, 'error-msg')).toBe('118px')

    // 刷新拿到更长内容：errorMsg 80 字符（自适应本会到 640），bankAccount 50 字符（自适应 424）
    vi.mocked(tdApi.getTransfers).mockResolvedValue(listResponse([
      transfer({
        ext: {
          ...transfer().ext,
          error_msg: 'f'.repeat(80),
          bank_account: 'c'.repeat(50),
        },
      }),
    ]))
    await wrapper.get('[data-test="td-transfers-refresh"]').trigger('click')
    await flushPromises()
    expect(wrapper.findAll('.stub-row')).toHaveLength(1)

    // 覆盖列仍等于覆盖值 118px（表头与数据行一致），不被新内容自适应拉宽
    expect(headerWidth(wrapper, 'error-msg')).toBe('118px')
    expect((wrapper.get('.stub-row .td-transfer__col--error-msg').element as HTMLElement).style.width)
      .toBe('118px')
    // 无覆盖列随新内容重新自适应：50 字符 * 8px + 24 = 424px
    expect(headerWidth(wrapper, 'bank-account')).toBe('424px')
    expect((wrapper.get('.stub-row .td-transfer__col--bank-account').element as HTMLElement).style.width)
      .toBe('424px')
    wrapper.unmount()
  })

  it('行首选择列固定 24px 工具列：无行内宽、无列宽手柄，样式规则固定 flex-basis', async () => {
    const wrapper = await mountLoaded()
    const headerSelect = wrapper.get('.td-transfers__header .td-transfer__col--select')
    const rowSelect = wrapper.get('.stub-row .td-transfer__col--select')

    expect((headerSelect.element as HTMLElement).style.width).toBe('')
    expect((rowSelect.element as HTMLElement).style.width).toBe('')
    expect(headerSelect.find('[data-test^="td-transfers-resize-"]').exists()).toBe(false)
    expect(rowSelect.find('[data-test^="td-transfers-resize-"]').exists()).toBe(false)
    // 手柄只为 COLUMNS 里的 13 列渲染（选择列不在其中）
    expect(headerColumnKeys(wrapper)).toHaveLength(13)
    expect(headerColumnKeys(wrapper)).not.toContain('select')

    expect(styleRuleBody('.td-transfer__col--select')).toContain('flex: 0 0 24px')
    wrapper.unmount()
  })
})

// ===== 实时 store 事件行（只用于 WS 隔离用例，不参与本 tab 渲染）=====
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

function tradeRow(overrides: Partial<TdTradeRow> = {}): TdTradeRow {
  const tradeId = overrides.trade_id ?? 't1'
  return {
    account_id: 'acc_a',
    date: SELECTED_DAY,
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

// ===== #1370：行排序（游标分页表走服务端 sort/dir：切换重查并重置游标 / 虚拟列表位置 / 选择）=====
describe('TransfersTab 行排序（#1370，服务端 sort/dir）', () => {
  /** 行排序本机存储键的字面值（独立于实现常量做 oracle） */
  const ROW_SORT_STORAGE_KEY = 'dztrader:table-row-sort:v1'
  const PAGE_ID = 'trading-data:transfers'
  const TRANSFER_KEYS = [
    'time', 'account', 'accountId', 'direction', 'amount', 'status', 'bankAccount',
    'plateSerial', 'bankSerial', 'futureSerial', 'errorMsg', 'tradeCode', 'currency',
  ] as const
  const TRANSFER_LABELS: Record<string, string> = {
    time: '时间',
    account: '账户名称',
    accountId: '账户 ID',
    direction: '方向',
    amount: '金额',
    status: '状态',
    bankAccount: '银行账号',
    plateSerial: '平台流水号',
    bankSerial: '银行流水号',
    futureSerial: '期货流水号',
    errorMsg: '错误信息',
    tradeCode: '交易码',
    currency: '币种',
  }
  /** 列 key → 服务端 `sort` 白名单字段（#1370 拍板；ext 明细映射 ext.<key>） */
  const TRANSFER_SORT_FIELDS: ReadonlyArray<readonly [string, string]> = [
    ['time', 'time'],
    ['account', 'account_id'],
    ['accountId', 'account_id'],
    ['direction', 'direction'],
    ['amount', 'amount'],
    ['status', 'status'],
    ['bankAccount', 'ext.bank_account'],
    ['plateSerial', 'ext.plate_serial'],
    ['bankSerial', 'ext.bank_serial'],
    ['futureSerial', 'ext.future_serial'],
    ['errorMsg', 'ext.error_msg'],
    ['tradeCode', 'ext.trade_code'],
    ['currency', 'ext.currency_id'],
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

  /** 转账流水行夹具：用唯一平台流水号区分行（同时是展示列与业务键片段） */
  function rowOf(
    plateSerial: number,
    overrides: Partial<TdTransferSerialRow> = {},
  ): TdTransferSerialRow {
    return transfer({
      ...overrides,
      ext: { ...transfer().ext, ...(overrides.ext ?? {}), plate_serial: plateSerial },
    })
  }

  async function mountTransfers(): Promise<ReturnType<typeof mount>> {
    const wrapper = mount(TransfersTab, { props: LIST_PROPS })
    await flushPromises()
    return wrapper
  }

  /** 当前渲染行序（平台流水号，来自数据行的展示单元格） */
  function plateSerials(wrapper: ReturnType<typeof mount>): string[] {
    return wrapper.findAll('.stub-row .td-transfer__col--plate-serial').map(node => node.text())
  }

  /** 表头数据列格（`role="columnheader"`）：由该列排序按钮反查 */
  function headerCellOf(wrapper: ReturnType<typeof mount>, key: string): HTMLElement {
    const button = wrapper.find(`[data-test="td-transfers-sort-${key}"]`)
    expect(button.exists(), `缺少 ${key} 的排序按钮`).toBe(true)
    const cell = button.element.closest('[role="columnheader"]')
    expect(cell, `缺少 ${key} 的列头`).not.toBeNull()
    return cell as HTMLElement
  }

  function indicatorOf(wrapper: ReturnType<typeof mount>, key: string): string {
    return wrapper.get(`[data-test="td-transfers-sort-${key}"] .ds-sort-header__indicator`).text()
  }

  async function clickSort(wrapper: ReturnType<typeof mount>, key: string): Promise<void> {
    const button = wrapper.find(`[data-test="td-transfers-sort-${key}"]`)
    expect(button.exists(), `缺少排序列头 ${key}`).toBe(true)
    await button.trigger('click')
    await flushPromises()
  }

  function lastTransferQuery(): Record<string, unknown> {
    const calls = vi.mocked(tdApi.getTransfers).mock.calls
    return calls[calls.length - 1]![0] as unknown as Record<string, unknown>
  }

  it('表头与行 ARIA 上下文：13 个数据列都有共享排序按钮、role=columnheader 且 aria-sort=none；选择列无排序入口', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValue(listResponse([
      rowOf(1),
      rowOf(2),
    ]))
    const wrapper = await mountTransfers()
    expect(wrapper.get('.td-transfers__grid').attributes('role')).toBe('table')
    const header = wrapper.get('.td-transfers__header')
    expect(header.attributes('role')).toBe('row')
    expect(wrapper.get('.td-transfers__body').attributes('role')).toBe('rowgroup')

    // 行首选择列是工具列：有 role=columnheader，但不可排（无 aria-sort、无排序按钮）
    const select = header.get('.td-transfer__col--select')
    expect(select.attributes('role')).toBe('columnheader')
    expect(select.attributes('aria-sort')).toBeUndefined()
    expect(select.find('.ds-sort-header').exists()).toBe(false)
    expect(select.findAll('button')).toHaveLength(0)

    const dataHeaders = header.findAll('.td-transfer__col--head')
    expect(dataHeaders).toHaveLength(TRANSFER_KEYS.length)
    for (const [index, key] of TRANSFER_KEYS.entries()) {
      const cell = dataHeaders[index]!
      expect(cell.attributes('role')).toBe('columnheader')
      expect(cell.attributes('aria-sort')).toBe('none')
      const sortButton = cell.find(`[data-test="td-transfers-sort-${key}"]`)
      expect(sortButton.exists(), `缺少 ${key} 的排序按钮`).toBe(true)
      expect(sortButton.element.tagName).toBe('BUTTON')
      expect(sortButton.classes()).toContain('ds-sort-header')
      expect(sortButton.attributes('type')).toBe('button')
      expect(sortButton.attributes('title')).toBe('点击排序：升序 → 降序 → 默认')
      expect(sortButton.get('.ds-sort-header__label').text()).toBe(TRANSFER_LABELS[key])
      expect(sortButton.get('.ds-sort-header__indicator').text()).toBe('')
      // 列宽手柄与排序按钮同级：手柄不在按钮内，二者直接挂在列头格下
      const resizer = cell.find(`[data-test="td-transfers-resize-${key}"]`)
      expect(resizer.exists()).toBe(true)
      expect(resizer.classes()).toContain('ds-col-resizer')
      expect(sortButton.find('.ds-col-resizer').exists()).toBe(false)
      expect(sortButton.element.parentElement).toBe(cell.element)
      expect(resizer.element.parentElement).toBe(cell.element)
    }
    // 整个表头只有 13 个排序按钮（选择列没有）
    expect(header.findAll('button.ds-sort-header')).toHaveLength(TRANSFER_KEYS.length)

    // 数据行 / 单元格同样补齐 table 语义；账户名称的 cell 容器不吞掉 TdAccountCell 的按钮语义
    const dataRows = wrapper.findAll('.td-transfer')
    expect(dataRows).toHaveLength(2)
    for (const dataRow of dataRows) {
      expect(dataRow.attributes('role')).toBe('row')
      expect(dataRow.findAll('[role="cell"]')).toHaveLength(TRANSFER_KEYS.length + 1)
      const accountWrap = dataRow.get('.td-transfer__cell-role')
      expect(accountWrap.attributes('role')).toBe('cell')
      expect(accountWrap.get('button.td-account-cell').attributes('role')).toBeUndefined()
      expect(accountWrap.get('.td-transfer__col--account').element)
        .toBe(accountWrap.get('button.td-account-cell').element)
    }
    wrapper.unmount()
  })

  it('三态循环：asc → desc → 取消；每次切换触发重查且不带 cursor；请求带 sort/dir 并替换渲染行序', async () => {
    vi.mocked(tdApi.getTransfers)
      .mockResolvedValueOnce(listResponse([rowOf(1), rowOf(2), rowOf(3)]))
      .mockResolvedValueOnce(listResponse([rowOf(3), rowOf(2), rowOf(1)]))
      .mockResolvedValueOnce(listResponse([rowOf(1), rowOf(2), rowOf(3)]))
      .mockResolvedValueOnce(listResponse([rowOf(2), rowOf(1), rowOf(3)]))
    const wrapper = await mountTransfers()
    expect(plateSerials(wrapper)).toEqual(['1', '2', '3'])
    expect(headerCellOf(wrapper, 'amount').getAttribute('aria-sort')).toBe('none')
    expect(indicatorOf(wrapper, 'amount')).toBe('')

    // 第一次点击：按金额升序重查（新首页请求不带 cursor），渲染服务端返回顺序
    await clickSort(wrapper, 'amount')
    expect(tdApi.getTransfers).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'amount', dir: 'asc' })
    expect(lastTransferQuery()).not.toHaveProperty('cursor')
    expect(headerCellOf(wrapper, 'amount').getAttribute('aria-sort')).toBe('ascending')
    expect(indicatorOf(wrapper, 'amount')).toBe('▲')
    expect(plateSerials(wrapper)).toEqual(['3', '2', '1'])
    expect(headerCellOf(wrapper, 'status').getAttribute('aria-sort')).toBe('none')

    // 第二次点击：降序重查（新首页请求不带 cursor）
    await clickSort(wrapper, 'amount')
    expect(tdApi.getTransfers).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'amount', dir: 'desc' })
    expect(lastTransferQuery()).not.toHaveProperty('cursor')
    expect(headerCellOf(wrapper, 'amount').getAttribute('aria-sort')).toBe('descending')
    expect(indicatorOf(wrapper, 'amount')).toBe('▼')
    expect(plateSerials(wrapper)).toEqual(['1', '2', '3'])

    // 第三次点击：取消回默认序，请求不带 sort / dir，也不带 cursor
    await clickSort(wrapper, 'amount')
    const cancelQuery = lastTransferQuery()
    expect(cancelQuery).toEqual(BASE_QUERY)
    expect('sort' in cancelQuery).toBe(false)
    expect('dir' in cancelQuery).toBe(false)
    expect('cursor' in cancelQuery).toBe(false)
    expect(headerCellOf(wrapper, 'amount').getAttribute('aria-sort')).toBe('none')
    expect(indicatorOf(wrapper, 'amount')).toBe('')
    expect(plateSerials(wrapper)).toEqual(['2', '1', '3'])
    wrapper.unmount()
  })

  it('加载更多后切换排序：新首页请求不带 cursor、旧游标不使用、已选行清空、虚拟列表回顶、渲染新页数据', async () => {
    vi.mocked(tdApi.getTransfers)
      .mockResolvedValueOnce(listResponse([rowOf(1), rowOf(2)], { next_cursor: 'c1' }))
      .mockResolvedValueOnce(listResponse([rowOf(3)], { next_cursor: 'c2' }))
      .mockResolvedValueOnce(listResponse([rowOf(4), rowOf(5)], { next_cursor: null }))
    const wrapper = await mountTransfers()
    expect(tdApi.getTransfers).toHaveBeenCalledTimes(1)

    // 先翻到第二页（带旧游标 c1）
    await wrapper.get('[data-test="stub-scroll-end"]').trigger('click')
    await flushPromises()
    expect(tdApi.getTransfers).toHaveBeenLastCalledWith({ ...BASE_QUERY, cursor: 'c1' })
    expect(plateSerials(wrapper)).toEqual(['1', '2', '3'])

    // 选中一行
    const firstCheckbox = wrapper.find('[data-test="td-transfer-select"]')
    expect((firstCheckbox.element as HTMLInputElement).checked).toBe(false)
    await firstCheckbox.trigger('change')
    await nextTick()
    expect((firstCheckbox.element as HTMLInputElement).checked).toBe(true)
    scrollToItem.mockClear()

    // 切换排序：清选择 + 虚拟列表回顶 + resetAndReload（不带旧游标）
    await clickSort(wrapper, 'amount')
    expect(tdApi.getTransfers).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'amount', dir: 'asc' })
    expect(lastTransferQuery()).not.toHaveProperty('cursor')
    expect(scrollToItem).toHaveBeenCalledWith(0)
    expect(plateSerials(wrapper)).toEqual(['4', '5'])
    expect(wrapper.findAll('[data-test="td-transfer-select"]')
      .every(box => !(box.element as HTMLInputElement).checked)).toBe(true)

    // 新首页 next_cursor=null：再次滚到底不使用旧游标 c2 / 不追加旧页数据
    const callsAfterSort = vi.mocked(tdApi.getTransfers).mock.calls.length
    await wrapper.get('[data-test="stub-scroll-end"]').trigger('click')
    await flushPromises()
    expect(tdApi.getTransfers).toHaveBeenCalledTimes(callsAfterSort)
    expect(plateSerials(wrapper)).toEqual(['4', '5'])
    wrapper.unmount()
  })

  it('加载更多 / 自动加载：排序激活时翻页带 cursor + sort + dir 并按服务端顺序追加；取消排序后翻页不带 sort/dir', async () => {
    vi.mocked(tdApi.getTransfers)
      .mockResolvedValueOnce(listResponse([rowOf(2), rowOf(1)], { next_cursor: 'c1' }))
      .mockResolvedValueOnce(listResponse([rowOf(1), rowOf(2)], { next_cursor: 'c2' }))
      .mockResolvedValueOnce(listResponse([rowOf(3), rowOf(4)], { next_cursor: null }))
      .mockResolvedValueOnce(listResponse([rowOf(4), rowOf(3), rowOf(2), rowOf(1)], { next_cursor: 'd1' }))
      .mockResolvedValueOnce(listResponse([rowOf(5)], { next_cursor: null }))
      .mockResolvedValueOnce(listResponse([rowOf(2), rowOf(1)], { next_cursor: 'n1' }))
      .mockResolvedValueOnce(listResponse([rowOf(9)], { next_cursor: null }))
    const wrapper = await mountTransfers()
    expect(tdApi.getTransfers).toHaveBeenCalledTimes(1)

    // 开启升序排序：重查首页
    await clickSort(wrapper, 'amount')
    expect(tdApi.getTransfers).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'amount', dir: 'asc' })
    expect(plateSerials(wrapper)).toEqual(['1', '2'])

    // 自动加载下一页：带 cursor + sort + dir；追加服务端返回顺序、不重复不遗漏
    await wrapper.get('[data-test="stub-scroll-end"]').trigger('click')
    await flushPromises()
    expect(tdApi.getTransfers).toHaveBeenLastCalledWith({
      ...BASE_QUERY,
      cursor: 'c2',
      sort: 'amount',
      dir: 'asc',
    })
    expect(plateSerials(wrapper)).toEqual(['1', '2', '3', '4'])

    // 切到降序（新首页无 cursor），再翻页仍带 cursor + sort + dir
    await clickSort(wrapper, 'amount')
    expect(tdApi.getTransfers).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'amount', dir: 'desc' })
    expect(lastTransferQuery()).not.toHaveProperty('cursor')
    expect(plateSerials(wrapper)).toEqual(['4', '3', '2', '1'])
    await wrapper.get('[data-test="stub-scroll-end"]').trigger('click')
    await flushPromises()
    expect(tdApi.getTransfers).toHaveBeenLastCalledWith({
      ...BASE_QUERY,
      cursor: 'd1',
      sort: 'amount',
      dir: 'desc',
    })
    expect(plateSerials(wrapper)).toEqual(['4', '3', '2', '1', '5'])

    // 取消排序：默认首页请求无 sort / dir / cursor；之后翻页也不带 sort / dir
    await clickSort(wrapper, 'amount')
    const cancelQuery = lastTransferQuery()
    expect(cancelQuery).toEqual(BASE_QUERY)
    expect('sort' in cancelQuery).toBe(false)
    expect('dir' in cancelQuery).toBe(false)
    expect(plateSerials(wrapper)).toEqual(['2', '1'])
    await wrapper.get('[data-test="stub-scroll-end"]').trigger('click')
    await flushPromises()
    const defaultPage2 = lastTransferQuery()
    expect(defaultPage2).toEqual({ ...BASE_QUERY, cursor: 'n1' })
    expect('sort' in defaultPage2).toBe(false)
    expect('dir' in defaultPage2).toBe(false)
    expect(plateSerials(wrapper)).toEqual(['2', '1', '9'])
    wrapper.unmount()
  })

  it('持久化：登录用户按 dztrader:table-row-sort:v1:<user_id> 恢复排序 → 首个请求带 sort/dir 且不带 cursor；点击后写新状态', async () => {
    signInAs(7)
    localStorage.setItem(
      `${ROW_SORT_STORAGE_KEY}:7`,
      `{"${PAGE_ID}":{"key":"amount","dir":"desc"}}`)
    vi.mocked(tdApi.getTransfers).mockResolvedValue(listResponse([
      rowOf(3),
      rowOf(2),
      rowOf(1),
    ]))
    const wrapper = await mountTransfers()
    expect(tdApi.getTransfers).toHaveBeenCalledTimes(1)
    expect(tdApi.getTransfers).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'amount', dir: 'desc' })
    expect(lastTransferQuery()).not.toHaveProperty('cursor')
    expect(headerCellOf(wrapper, 'amount').getAttribute('aria-sort')).toBe('descending')
    expect(indicatorOf(wrapper, 'amount')).toBe('▼')
    expect(plateSerials(wrapper)).toEqual(['3', '2', '1'])
    expect(localStorage.getItem(`${ROW_SORT_STORAGE_KEY}:7`)).toBe(
      `{"${PAGE_ID}":{"key":"amount","dir":"desc"}}`)
    expect(localStorage.getItem(ROW_SORT_STORAGE_KEY)).toBeNull()
    // 排序不写列状态存储
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBeNull()
    expect(localStorage.getItem(`${TABLE_COLUMN_STATE_STORAGE_KEY}:7`)).toBeNull()

    // 点击同列：desc → 取消（无 sort/dir 请求；本机条目清除）
    vi.mocked(tdApi.getTransfers).mockResolvedValue(listResponse([rowOf(2), rowOf(1)]))
    await clickSort(wrapper, 'amount')
    expect(tdApi.getTransfers).toHaveBeenLastCalledWith(BASE_QUERY)
    expect(plateSerials(wrapper)).toEqual(['2', '1'])
    expect(localStorage.getItem(`${ROW_SORT_STORAGE_KEY}:7`)).toBeNull()

    // 再点击：升序 → 落盘 asc
    vi.mocked(tdApi.getTransfers).mockResolvedValue(listResponse([rowOf(1), rowOf(2)]))
    await clickSort(wrapper, 'amount')
    expect(tdApi.getTransfers).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'amount', dir: 'asc' })
    expect(localStorage.getItem(`${ROW_SORT_STORAGE_KEY}:7`)).toBe(
      `{"${PAGE_ID}":{"key":"amount","dir":"asc"}}`)
    expect(localStorage.getItem(ROW_SORT_STORAGE_KEY)).toBeNull()
    wrapper.unmount()
  })

  it('持久化未知列 / 坏方向：回落无排序，首个请求不带 sort/dir', async () => {
    signInAs(7)
    localStorage.setItem(
      `${ROW_SORT_STORAGE_KEY}:7`,
      `{"${PAGE_ID}":{"key":"removedColumn","dir":"asc"}}`)
    vi.mocked(tdApi.getTransfers).mockResolvedValue(listResponse([rowOf(1)]))
    const first = await mountTransfers()
    expect(tdApi.getTransfers).toHaveBeenLastCalledWith(BASE_QUERY)
    const firstQuery = lastTransferQuery()
    expect('sort' in firstQuery).toBe(false)
    expect('dir' in firstQuery).toBe(false)
    expect(headerCellOf(first, 'amount').getAttribute('aria-sort')).toBe('none')
    first.unmount()

    localStorage.setItem(
      `${ROW_SORT_STORAGE_KEY}:7`,
      `{"${PAGE_ID}":{"key":"amount","dir":"up"}}`)
    vi.mocked(tdApi.getTransfers).mockClear()
    const second = await mountTransfers()
    expect(tdApi.getTransfers).toHaveBeenCalledTimes(1)
    const secondQuery = lastTransferQuery()
    expect(secondQuery).toEqual(BASE_QUERY)
    expect('sort' in secondQuery).toBe(false)
    expect('dir' in secondQuery).toBe(false)
    second.unmount()
  })

  it('列 key → 服务端白名单字段映射：13 列全覆盖（账户名称 / 账户 ID 同映射 account_id，ext 明细映射 ext.<key>）', async () => {
    expect(TRANSFER_SORT_FIELDS.map(([key]) => key)).toEqual([...TRANSFER_KEYS])
    vi.mocked(tdApi.getTransfers).mockResolvedValue(listResponse([rowOf(1), rowOf(2)]))
    const wrapper = await mountTransfers()
    for (const [index, [key, field]] of TRANSFER_SORT_FIELDS.entries()) {
      await clickSort(wrapper, key)
      const query = vi.mocked(tdApi.getTransfers).mock.calls[index + 1]![0] as unknown as Record<string, unknown>
      expect(query.sort, `${key} 列应映射到 ${field}`).toBe(field)
      expect(query.dir).toBe('asc')
      expect(query).not.toHaveProperty('cursor')
    }
    expect(tdApi.getTransfers).toHaveBeenCalledTimes(TRANSFER_SORT_FIELDS.length + 1)
    wrapper.unmount()
  })

  it('排序只改行序：列顺序 / 显隐 / 列宽 / 列状态存储均不变；取消回默认请求（无 sort/dir）与默认响应顺序', async () => {
    const seedOrder = [
      'amount', 'time', 'account', 'accountId', 'direction', 'status', 'bankAccount',
      'plateSerial', 'bankSerial', 'futureSerial', 'errorMsg', 'tradeCode', 'currency',
    ]
    const seedVisible = seedOrder.filter(key => key !== 'errorMsg')
    const rawBefore = JSON.stringify({
      [PAGE_ID]: {
        version: TABLE_COLUMN_STATE_VERSION,
        order: seedOrder,
        visible: seedVisible,
        widths: { time: 180, amount: 90 },
      },
    })
    localStorage.setItem(TABLE_COLUMN_STATE_STORAGE_KEY, rawBefore)
    vi.mocked(tdApi.getTransfers)
      .mockResolvedValueOnce(listResponse([rowOf(1), rowOf(2), rowOf(3)]))
      .mockResolvedValueOnce(listResponse([rowOf(3), rowOf(2), rowOf(1)]))
      .mockResolvedValueOnce(listResponse([rowOf(1), rowOf(2), rowOf(3)]))
      .mockResolvedValueOnce(listResponse([rowOf(2), rowOf(1), rowOf(3)]))
    const wrapper = await mountTransfers()
    expect(plateSerials(wrapper)).toEqual(['1', '2', '3'])
    expect(headerColumnKeys(wrapper)).toEqual(seedVisible)
    expect(headerCellOf(wrapper, 'time').style.width).toBe('180px')
    expect(headerCellOf(wrapper, 'amount').style.width).toBe('90px')
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBe(rawBefore)

    // 按金额升序：只改行序；表头列顺序 / 显隐 / 每列宽度 / 列状态存储原样不动
    await clickSort(wrapper, 'amount')
    expect(plateSerials(wrapper)).toEqual(['3', '2', '1'])
    expect(headerColumnKeys(wrapper)).toEqual(seedVisible)
    expect(headerCellOf(wrapper, 'time').style.width).toBe('180px')
    expect(headerCellOf(wrapper, 'amount').style.width).toBe('90px')
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBe(rawBefore)
    expect(Object.keys(JSON.parse(rawBefore)[PAGE_ID]).sort()).toEqual([
      'order', 'version', 'visible', 'widths',
    ])

    // 降序后再取消排序：回默认请求（无 sort/dir）与默认响应顺序，列状态仍不变
    await clickSort(wrapper, 'amount')
    expect(tdApi.getTransfers).toHaveBeenLastCalledWith({ ...BASE_QUERY, sort: 'amount', dir: 'desc' })
    await clickSort(wrapper, 'amount')
    expect(tdApi.getTransfers).toHaveBeenLastCalledWith(BASE_QUERY)
    expect(plateSerials(wrapper)).toEqual(['2', '1', '3'])
    expect(headerColumnKeys(wrapper)).toEqual(seedVisible)
    expect(headerCellOf(wrapper, 'time').style.width).toBe('180px')
    expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBe(rawBefore)
    wrapper.unmount()
  })
})
