import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import { createPinia, setActivePinia } from 'pinia'
import OrderTicketPanel from '../OrderTicketPanel.vue'
import { ApiError } from '@/api/client'
import { tdApi } from '@/api/td'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { useTdPositionsStore } from '@/stores/tdPositions'
import { useProcessStore } from '@/stores/process'
import { useProgressStore } from '@/stores/progress'
import {
  ORDER_TICKET_REPORT_TIMEOUT_MS,
  ORDER_TICKET_REPORT_TIMEOUT_TEXT,
} from '@/composables/orderTicket'
import {
  notifyOrderTicketReport,
  resetOrderTicketForTest,
  useOrderTicket,
} from '@/composables/useOrderTicket'
import { resetFloatingWindowForTest } from '@/composables/useFloatingWindow'
import type {
  TdOrderRow,
  TdOrdersResponse,
  TdPlaceOrderBody,
  TdPlaceOrderResponse,
  TdPositionRow,
  TdPositionsResponse,
  TdStatusPayload,
} from '@/types/api'

// 下单板组件（#554）：字段完整性、账户/合约/策略候选、开平口径提示、校验与提交等待态、
// 真实提交请求体、回报/超时/失败三条退出路径、持仓截面与刷新、预填只填不提交。
//
// 断言的是 DOM 与 emit/网络边界（`tdApi.placeOrder` 的入参），不断言组件内部实现。

vi.mock('@/api/td', () => ({
  tdApi: {
    getPositions: vi.fn(),
    getOrders: vi.fn(),
    placeOrder: vi.fn(),
  },
}))

function position(overrides: Partial<TdPositionRow> = {}): TdPositionRow {
  return {
    account_id: 'acc_a',
    date: '20261201',
    instrument_id: 'rb2701',
    exchange_id: 'SHFE',
    direction: 'Long',
    volume: 2,
    frozen_volume: 0,
    today_volume: 1,
    yd_volume: 1,
    price: 3512.5,
    price_decimals: 1,
    seq: 10,
    ...overrides,
  }
}

function order(overrides: Partial<TdOrderRow> = {}): TdOrderRow {
  const orderId = overrides.order_id ?? 1
  return {
    account_id: 'acc_a',
    date: '20261201',
    order_id: orderId,
    strategy_id: '/manual',
    instrument_id: 'rb2701',
    exchange_id: 'SHFE',
    direction: 'Long',
    position_effect: 'Open',
    price_type: 'Limit',
    status: 'NotTraded',
    price: 3000,
    volume: 1,
    volume_traded: 0,
    remark: '',
    time: 32_400,
    avg_price: null,
    price_decimals: 1,
    avg_price_decimals: 1,
    seq: orderId,
    sort_key: `k-${String(orderId).padStart(6, '0')}`,
    ...overrides,
  }
}

function statusPayload(accountId: string, state: TdStatusPayload['state']): TdStatusPayload {
  return {
    account_id: accountId,
    state,
    date: '20261201',
    login_time: '2026-12-01 09:00:00',
    progress_desc: '',
    progress_min: 0,
    progress_max: 10,
    progress_current: 10,
    last_error: null,
    ext: {},
  }
}

const positionsResponse: TdPositionsResponse = {
  available: true,
  trading_day: '20261201',
  online_accounts: ['acc_a'],
  items: [position(), position({ instrument_id: 'ag2701', volume: 1, seq: 11 })],
  next_cursor: null,
}
const ordersResponse: TdOrdersResponse = {
  available: true,
  trading_day: '20261201',
  online_accounts: ['acc_a'],
  items: [order({ order_id: 7, instrument_id: 'cu2701' })],
  next_cursor: null,
}

// ===== 账户/进程镜像夹具（组件只读这些 store，不 init/dispose）=====

/** 一个「网关运行 + 会话就绪」的账户 */
function addReadyAccount(accountId = 'acc_a', accountName = '主账户'): void {
  const accounts = useTdAccountsStore()
  accounts.registry = [
    ...accounts.registry,
    { account_id: accountId, account_name: accountName, gateway: 'dztd_ctp', enabled: true },
  ]
  accounts.statuses = { ...accounts.statuses, [accountId]: statusPayload(accountId, 'Ready') }
  useProgressStore().applyProgress(accountId, { min: 0, max: 10, current: 10 })
}

function runGateway(): void {
  useProcessStore().statuses = {
    dztd_ctp: { name: 'dztd_ctp', state: 'Running', pid: 100 },
  }
}

let wrappers: VueWrapper[] = []

async function mountPanel(): Promise<VueWrapper> {
  const wrapper = mount(OrderTicketPanel)
  wrappers.push(wrapper)
  await flushPromises()
  return wrapper
}

beforeEach(() => {
  setActivePinia(createPinia())
  runGateway()
  addReadyAccount()
  vi.mocked(tdApi.getPositions).mockResolvedValue(positionsResponse)
  vi.mocked(tdApi.getOrders).mockResolvedValue(ordersResponse)
  vi.mocked(tdApi.placeOrder).mockResolvedValue({ ok: true, order_id: 42 })
})

afterEach(() => {
  vi.useRealTimers()
  for (const wrapper of wrappers) wrapper.unmount()
  wrappers = []
  resetOrderTicketForTest()
  resetFloatingWindowForTest()
  vi.clearAllMocks()
})

/** 填一张合法的单（默认与快照里的 acc_a/rb2701 对齐） */
async function fillValidOrder(
  wrapper: VueWrapper,
  values: { price?: string; volume?: string; direction?: 'Long' | 'Short'; effect?: string } = {},
): Promise<void> {
  await wrapper.get('[data-test="order-ticket-account"]').setValue('acc_a')
  await wrapper.get('[data-test="order-ticket-instrument"]').setValue('rb2701')
  if (values.direction) {
    await wrapper.get('[data-test="order-ticket-direction"]').setValue(values.direction)
  }
  if (values.effect) {
    await wrapper.get('[data-test="order-ticket-position-effect"]').setValue(values.effect)
  }
  await wrapper.get('[data-test="order-ticket-price"]').setValue(values.price ?? '3512.5')
  await wrapper.get('[data-test="order-ticket-volume"]').setValue(values.volume ?? '2')
}

function submitButton(wrapper: VueWrapper) {
  return wrapper.get('[data-test="order-ticket-submit"]')
}

describe('订单表单字段（#554 AC：字段完整、默认值、无自动提交）', () => {
  it('七个字段齐全，方向默认买、开平默认开仓、策略标识默认 /manual、价格与手数为空', async () => {
    const wrapper = await mountPanel()
    for (const field of ['account', 'instrument', 'direction', 'position-effect', 'price', 'volume', 'strategy']) {
      expect(wrapper.find(`[data-test="order-ticket-${field}"]`).exists(), field).toBe(true)
    }
    expect((wrapper.get('[data-test="order-ticket-direction"]').element as HTMLSelectElement).value)
      .toBe('Long')
    expect((wrapper.get('[data-test="order-ticket-position-effect"]').element as HTMLSelectElement).value)
      .toBe('Open')
    expect((wrapper.get('[data-test="order-ticket-strategy"]').element as HTMLInputElement).value)
      .toBe('/manual')
    expect((wrapper.get('[data-test="order-ticket-price"]').element as HTMLInputElement).value).toBe('')
    expect((wrapper.get('[data-test="order-ticket-volume"]').element as HTMLInputElement).value).toBe('')
  })

  it('开平是显式四选：开仓/平仓/平今/平昨，且没有「自动」', async () => {
    const wrapper = await mountPanel()
    const optionTexts = wrapper
      .get('[data-test="order-ticket-position-effect"]')
      .findAll('option')
      .map(option => option.text())
    expect(optionTexts).toEqual(['开仓', '平仓', '平今', '平昨'])
    expect(optionTexts).not.toContain('自动')
  })

  it('打开面板不自动提交（没有任何请求）', async () => {
    await mountPanel()
    expect(tdApi.placeOrder).not.toHaveBeenCalled()
  })
})

describe('账户下拉（#554 AC：只列 Ready 账户；不可用账户给出原因）', () => {
  it('只列就绪账户，并在下方说明不可用账户的原因', async () => {
    const accounts = useTdAccountsStore()
    accounts.registry = [
      ...accounts.registry,
      { account_id: 'acc_b', account_name: '备用账户', gateway: 'dztd_ctp', enabled: true },
    ]
    // acc_b 网关在跑但从未登录 → 不可用；原因应出现在提示里
    const wrapper = await mountPanel()

    const options = wrapper
      .get('[data-test="order-ticket-account"]')
      .findAll('option')
      .map(option => option.text())
    expect(options).toContain('主账户')
    expect(options).not.toContain('备用账户')
    expect(wrapper.get('[data-test="order-ticket-accounts-hint"]').text())
      .toContain('备用账户（未登录）')
  })

  it('没有就绪账户时下拉禁用、不可提交', async () => {
    // 清掉账户镜像：既不应有可选账户，也不应出现「全部不可用」的误导
    const accounts = useTdAccountsStore()
    accounts.registry = []
    accounts.statuses = {}
    const wrapper = await mountPanel()
    expect((wrapper.get('[data-test="order-ticket-account"]').element as HTMLSelectElement).disabled)
      .toBe(true)
    expect(submitButton(wrapper).attributes('disabled')).toBeDefined()
    expect(wrapper.get('[data-test="order-ticket-no-accounts"]').text())
      .toContain('暂无已登记交易账户')
  })
})

describe('合约与策略候选（#554 AC）', () => {
  it('合约可手输，候选来自持仓与委托中出现过的合约', async () => {
    const wrapper = await mountPanel()
    const input = wrapper.get('[data-test="order-ticket-instrument"]')
    // 必须是可自由输入的文本框（要能对没有持仓的合约建仓）
    expect(input.element.tagName).toBe('INPUT')
    expect(input.attributes('type')).toBe('text')

    const datalistId = input.attributes('list')
    const candidates = wrapper.find(`#${datalistId}`).findAll('option').map(option => option.attributes('value'))
    expect(candidates).toEqual(['ag2701', 'cu2701', 'rb2701'])
  })

  it('策略标识可改写任意文本，候选来自运行中策略进程', async () => {
    useProcessStore().statuses = {
      ...useProcessStore().statuses,
      stg_demo: { name: 'stg_demo', state: 'Running', pid: 200 },
      stg_stopped: { name: 'stg_stopped', state: 'Stopped', pid: 0 },
    }
    const wrapper = await mountPanel()
    const input = wrapper.get('[data-test="order-ticket-strategy"]')
    const datalistId = input.attributes('list')
    const candidates = wrapper.find(`#${datalistId}`).findAll('option').map(option => option.attributes('value'))
    expect(candidates).toEqual(['stg_demo'])

    await input.setValue('stg_demo')
    await fillValidOrder(wrapper)
    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    // 自定义策略标识原样提交（不校验策略是否存在）
    expect(vi.mocked(tdApi.placeOrder).mock.calls[0][0].strategy_id).toBe('stg_demo')
  })

  it('策略标识旁必须提示「该策略会收到它没下的回报」的副作用', async () => {
    const wrapper = await mountPanel()
    expect(wrapper.get('[data-test="order-ticket-strategy-hint"]').text())
      .toContain('会让该策略进程收到这笔它没下的委托回报')
  })
})

describe('价格与手数（#554 AC：价格小数位参考、非法价格/手数不可提交）', () => {
  it('显示该合约价格小数位参考；无持仓/委托记录时说明未知', async () => {
    const wrapper = await mountPanel()
    const instrument = wrapper.get('[data-test="order-ticket-instrument"]')

    await instrument.setValue('rb2701')
    expect(wrapper.get('[data-test="order-ticket-decimals"]').text()).toBe('该合约价格小数位参考：1 位')

    await instrument.setValue('zz9999')
    expect(wrapper.get('[data-test="order-ticket-decimals"]').text())
      .toContain('价格小数位未知')
  })

  it('价格为空/非法、手数为空/非正整数时提交按钮禁用并给出原因', async () => {
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    expect(submitButton(wrapper).attributes('disabled')).toBeUndefined()

    await wrapper.get('[data-test="order-ticket-price"]').setValue('abc')
    expect(submitButton(wrapper).attributes('disabled')).toBeDefined()
    expect(wrapper.get('[data-test="order-ticket-validation"]').text())
      .toBe('委托价格格式不正确：请输入大于 0 的十进制数字')

    await wrapper.get('[data-test="order-ticket-price"]').setValue('3512.5')
    await wrapper.get('[data-test="order-ticket-volume"]').setValue('1.5')
    expect(submitButton(wrapper).attributes('disabled')).toBeDefined()
    expect(wrapper.get('[data-test="order-ticket-validation"]').text()).toBe('手数必须是正整数')
  })

  it('字段内按 Enter 不会隐式提交（真实委托只能走按钮）', async () => {
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    expect(submitButton(wrapper).attributes('disabled')).toBeUndefined()

    const price = wrapper.get('[data-test="order-ticket-price"]').element as HTMLInputElement
    // 模拟键盘 Enter 的默认行为：若未被 preventDefault，浏览器会对 form 做隐式提交
    const enter = new KeyboardEvent('keydown', { key: 'Enter', bubbles: true, cancelable: true })
    price.dispatchEvent(enter)

    expect(enter.defaultPrevented).toBe(true)
    expect(tdApi.placeOrder).not.toHaveBeenCalled()
  })

  it('价格与手数合法时提交按钮文案 = 动作摘要（方向+开平+手数）', async () => {
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper, { direction: 'Short', effect: 'CloseToday', volume: '5' })
    expect(submitButton(wrapper).text()).toBe('卖出平今 5 手')
  })
})

describe('开平旁的「平仓等同平昨」说明（#554 AC：只说明、不自动改写）', () => {
  it('上期所且今仓 > 0 → 显示说明，且用户选择的开平不被改写', async () => {
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    expect(wrapper.find('[data-test="order-ticket-close-hint"]').exists()).toBe(true)
    expect(wrapper.get('[data-test="order-ticket-close-hint"]').text())
      .toBe('该交易所的平仓等同平昨，今仓需改为平今')
    // 说明出现不改变用户的选择：仍是默认的开仓
    expect((wrapper.get('[data-test="order-ticket-position-effect"]').element as HTMLSelectElement).value)
      .toBe('Open')
  })

  it('非上期所/能源中心且今仓 > 0 → 不显示说明', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue({
      ...positionsResponse,
      items: [position({ exchange_id: 'DCE' })],
    })
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    expect(wrapper.find('[data-test="order-ticket-close-hint"]').exists()).toBe(false)
  })

  it('今仓为 0 → 不显示说明（平仓不会被当作平昨拒单）', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue({
      ...positionsResponse,
      items: [position({ today_volume: 0, yd_volume: 2 })],
    })
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    expect(wrapper.find('[data-test="order-ticket-close-hint"]').exists()).toBe(false)
  })
})

describe('提交与等待态（#554 AC + 契约 webui-ws §5 第 17 条）', () => {
  it('提交请求体符合契约，成功后进入等待态且表单内容保留', async () => {
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper, { volume: '3' })
    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    await flushPromises()

    const body = vi.mocked(tdApi.placeOrder).mock.calls[0][0] as TdPlaceOrderBody
    expect(body).toEqual({
      account_id: 'acc_a',
      instrument_id: 'rb2701',
      direction: 'Long',
      position_effect: 'Open',
      price: 3512.5,
      volume: 3,
      strategy_id: '/manual',
    })
    // 等待态：按钮禁用且不再是动作摘要
    expect(submitButton(wrapper).attributes('disabled')).toBeDefined()
    expect(submitButton(wrapper).text()).toBe('提交中…')
    expect(wrapper.get('[data-test="order-ticket-status"]').text())
      .toBe('已提交，委托编号 42（等待回报…）')
    // 表单内容保留（便于连续下几笔相似的单）
    expect((wrapper.get('[data-test="order-ticket-price"]').element as HTMLInputElement).value).toBe('3512.5')
    expect((wrapper.get('[data-test="order-ticket-volume"]').element as HTMLInputElement).value).toBe('3')
  })

  it('收到同一 order_id 的回报后退出等待态', async () => {
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    await flushPromises()
    expect(submitButton(wrapper).attributes('disabled')).toBeDefined()

    notifyOrderTicketReport(order({ order_id: 42, status: 'NotTraded' }))
    await nextTick()

    expect(submitButton(wrapper).attributes('disabled')).toBeUndefined()
    expect(wrapper.get('[data-test="order-ticket-status"]').text()).toBe('已收到回报：未成交（委托编号 42）')
  })

  it('回报先于 HTTP 响应到达时也直接收口，不白等到超时（fire-and-forget 的竞态）', async () => {
    let resolvePlace: (value: TdPlaceOrderResponse) => void = () => {}
    vi.mocked(tdApi.placeOrder).mockImplementation(() => new Promise<TdPlaceOrderResponse>((resolve) => {
      resolvePlace = resolve
    }))
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    await nextTick()

    // 派单响应还没回来，回报先到
    notifyOrderTicketReport(order({ order_id: 42, status: 'NotTraded' }))
    resolvePlace({ ok: true, order_id: 42 })
    await flushPromises()

    expect(submitButton(wrapper).attributes('disabled')).toBeUndefined()
    expect(wrapper.get('[data-test="order-ticket-status"]').text())
      .toBe('已收到回报：未成交（委托编号 42）')
  })

  it('别的 order_id 的回报不清等待态（只关联自己那笔）', async () => {
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    await flushPromises()

    notifyOrderTicketReport(order({ order_id: 7, status: 'NotTraded' }))
    await nextTick()

    expect(submitButton(wrapper).attributes('disabled')).toBeDefined()
    expect(wrapper.get('[data-test="order-ticket-status"]').text())
      .toBe('已提交，委托编号 42（等待回报…）')
  })

  it('等待中重复提交不会发出第二笔单', async () => {
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    await flushPromises()
    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    await flushPromises()
    expect(tdApi.placeOrder).toHaveBeenCalledTimes(1)
  })

  it('超时只退出等待并提示未确认，不得判定为失败，表单保留', async () => {
    vi.useFakeTimers()
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    await flushPromises()
    expect(submitButton(wrapper).attributes('disabled')).toBeDefined()

    await vi.advanceTimersByTimeAsync(ORDER_TICKET_REPORT_TIMEOUT_MS)
    await nextTick()

    expect(submitButton(wrapper).attributes('disabled')).toBeUndefined()
    expect(wrapper.get('[data-test="order-ticket-status"]').text())
      .toBe(ORDER_TICKET_REPORT_TIMEOUT_TEXT)
    // 不是失败：错误区不出现
    expect(wrapper.find('[data-test="order-ticket-error"]').exists()).toBe(false)
    expect((wrapper.get('[data-test="order-ticket-volume"]').element as HTMLInputElement).value).toBe('2')
  })

  it('柜台/网关拒单的回报显示 remark 原因', async () => {
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    await flushPromises()

    notifyOrderTicketReport(order({ order_id: 42, status: 'Rejected', remark: '平今仓位不足' }))
    await nextTick()

    expect(submitButton(wrapper).attributes('disabled')).toBeUndefined()
    expect(wrapper.get('[data-test="order-ticket-error"]').text()).toBe('委托被拒：平今仓位不足')
  })

  it('提交失败（账户离线）立刻退出等待并给出可读原因', async () => {
    vi.mocked(tdApi.placeOrder).mockRejectedValue(
      new ApiError(409, { error: 'account offline', code: 'account_offline' }),
    )
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    await flushPromises()

    expect(submitButton(wrapper).attributes('disabled')).toBeUndefined()
    expect(wrapper.get('[data-test="order-ticket-error"]').text())
      .toBe('交易账户未就绪（未登录或离线）')
    // 失败不清空用户输入
    expect((wrapper.get('[data-test="order-ticket-price"]').element as HTMLInputElement).value).toBe('3512.5')
  })
})

describe('持仓截面（#554 AC：打开时拉取、标注截至时刻、手动刷新、不订阅推送）', () => {
  it('打开时拉一次持仓与委托端点，并标注「截至 HH:MM:SS」', async () => {
    const wrapper = await mountPanel()
    expect(tdApi.getPositions).toHaveBeenCalledTimes(1)
    expect(tdApi.getOrders).toHaveBeenCalledTimes(1)
    expect(wrapper.get('[data-test="order-ticket-snapshot-at"]').text())
      .toMatch(/^截至 \d{2}:\d{2}:\d{2}$/)
  })

  it('选定账户与合约后展示该组合的持仓明细（多/空两行；无该方向显示占位）', async () => {
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)

    const cells = wrapper
      .get('[data-test="order-ticket-position-long"]')
      .findAll('td')
      .map(cell => cell.text())
    expect(cells).toEqual(['多', '2', '1', '1', '0', '3512.5'])

    const shortCells = wrapper
      .get('[data-test="order-ticket-position-short"]')
      .findAll('td')
      .map(cell => cell.text())
    expect(shortCells).toEqual(['空', '—', '—', '—', '—', '—'])
  })

  it('未选齐账户与合约时提示先选择', async () => {
    const wrapper = await mountPanel()
    expect(wrapper.get('[data-test="order-ticket-position-empty"]').text())
      .toBe('选择账户与合约后显示持仓截面')
  })

  it('持仓截面只用自己拉的快照：页面级持仓 store 的推送不改变面板显示', async () => {
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    expect(wrapper.get('[data-test="order-ticket-position-long"]').findAll('td')[1].text()).toBe('2')

    // 页面级 store 收到一条“更新”（模拟 WS 推送）：面板若复用它，这里就会变成 99
    useTdPositionsStore().applyPositionEvent(position({ volume: 99, seq: 99 }))
    await nextTick()
    expect(useTdPositionsStore().rows).toHaveLength(1)
    expect(wrapper.get('[data-test="order-ticket-position-long"]').findAll('td')[1].text()).toBe('2')
  })

  it('快照内该组合无持仓时明确说「快照内无持仓」，不是「交易数据不可用」', async () => {
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    await wrapper.get('[data-test="order-ticket-instrument"]').setValue('zz9999')
    expect(wrapper.get('[data-test="order-ticket-position-empty"]').text())
      .toBe('该账户此合约在快照内无持仓')
  })

  it('点刷新重新拉一次快照', async () => {
    const wrapper = await mountPanel()
    expect(tdApi.getPositions).toHaveBeenCalledTimes(1)
    await wrapper.get('[data-test="order-ticket-refresh"]').trigger('click')
    await flushPromises()
    expect(tdApi.getPositions).toHaveBeenCalledTimes(2)
  })

  it('持仓快照降级时说明原因且不阻止下单（截面只是参考）', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue({ available: false, reason: 'not_found' })
    const wrapper = await mountPanel()
    expect(wrapper.get('[data-test="order-ticket-snapshot-error"]').text())
      .toContain('持仓截面暂不可用')

    await fillValidOrder(wrapper)
    expect(submitButton(wrapper).attributes('disabled')).toBeUndefined()
  })
})

describe('预填（#554 AC：双击持仓行只填表、不自动提交）', () => {
  it('预填方向/手数/开平/合约，价格留空，且不自动提交', async () => {
    useOrderTicket().openWith({
      account_id: 'acc_a',
      instrument_id: 'ag2701',
      direction: 'Short',
      position_effect: 'Close',
      price: '',
      volume: '1',
      strategy_id: '/manual',
    })
    const wrapper = await mountPanel()

    expect((wrapper.get('[data-test="order-ticket-instrument"]').element as HTMLInputElement).value)
      .toBe('ag2701')
    expect((wrapper.get('[data-test="order-ticket-direction"]').element as HTMLSelectElement).value)
      .toBe('Short')
    expect((wrapper.get('[data-test="order-ticket-position-effect"]').element as HTMLSelectElement).value)
      .toBe('Close')
    expect((wrapper.get('[data-test="order-ticket-volume"]').element as HTMLInputElement).value)
      .toBe('1')
    expect((wrapper.get('[data-test="order-ticket-price"]').element as HTMLInputElement).value).toBe('')
    expect(tdApi.placeOrder).not.toHaveBeenCalled()
  })

  it('已打开时再次预填会原地替换内容（单实例、换合约不新开窗口）', async () => {
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)

    useOrderTicket().openWith({
      account_id: 'acc_a',
      instrument_id: 'cu2701',
      direction: 'Long',
      position_effect: 'Open',
      price: '',
      volume: '2',
      strategy_id: '/manual',
    })
    await nextTick()

    expect((wrapper.get('[data-test="order-ticket-instrument"]').element as HTMLInputElement).value)
      .toBe('cu2701')
    expect((wrapper.get('[data-test="order-ticket-price"]').element as HTMLInputElement).value).toBe('')
  })
})
