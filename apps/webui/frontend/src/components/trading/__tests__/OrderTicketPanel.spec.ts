import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import { createPinia, setActivePinia } from 'pinia'
import postcss, { type Root, type Rule } from 'postcss'
import OrderTicketPanel from '../OrderTicketPanel.vue'
import { ApiError } from '@/api/client'
import { tdApi } from '@/api/td'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { useTdPositionsStore } from '@/stores/tdPositions'
import { useProcessStore } from '@/stores/process'
import { useProgressStore } from '@/stores/progress'
import { useToastStore } from '@/stores/toast'
import { useNotifyStore } from '@/stores/notify'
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
import { nonStrategyConfig, strategyConfig } from '@/test-utils/processConfig'
import type {
  TdOrderRow,
  TdOrdersResponse,
  TdPlaceOrderBody,
  TdPlaceOrderResponse,
  TdPositionRow,
  TdPositionsResponse,
  TdStatusPayload,
} from '@/types/api'

// 下单板组件（#554，用户 8080 验收后的紧凑形态）：字段完整性、账户下拉（就绪可选 + 未就绪
// 禁用并标原因）、合约/策略候选、行情占位、方向红绿单选、开平四选、校验与提交等待态、真实
// 提交请求体、回报/超时/失败三条退出路径（走 toast 反馈）、预填只填不提交。
//
// 断言的是 DOM 与网络边界（`tdApi.placeOrder` 的入参）与 toast 文案，不断言组件内部实现。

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
    open_price: 3510.0,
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
    progress_current: state === 'Ready' ? 10 : 0,
    last_error: null,
    // #790：settlement_unconfirmed 是 required 字段（契约 td-status §2.1），测试恒为正常
    settlement_unconfirmed: false,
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

function runGateway(): void {
  useProcessStore().statuses = {
    dztd_ctp: { name: 'dztd_ctp', state: 'Running', pid: 100 },
  }
}

/** 登记一个账户并给会话状态：Ready = 就绪可选；Idle = 未登录（下拉里的禁用项） */
function addAccount(accountId: string, accountName: string, state: TdStatusPayload['state']): void {
  const accounts = useTdAccountsStore()
  accounts.registry = [
    ...accounts.registry,
    { account_id: accountId, account_name: accountName, gateway: 'dztd_ctp', enabled: true },
  ]
  accounts.statuses = { ...accounts.statuses, [accountId]: statusPayload(accountId, state) }
  useProgressStore().applyProgress(accountId, state === 'Ready'
    ? { min: 0, max: 10, current: 10 }
    : { min: 0, max: 10, current: 0 })
}

let wrappers: VueWrapper[] = []

async function mountPanel(): Promise<VueWrapper> {
  const wrapper = mount(OrderTicketPanel)
  wrappers.push(wrapper)
  await flushPromises()
  return wrapper
}

/** 打开 Dropdown 菜单并点选一条目（找不到则抛出，避免静默跳过） */
async function selectDropdown(
  wrapper: VueWrapper,
  testId: string,
  itemText: string,
): Promise<void> {
  const root = wrapper.get(`[data-test="${testId}"]`)
  await root.get('button.ds-dropdown__trigger').trigger('click')
  const item = root.findAll('.ds-dropdown__item').find(node => node.text().includes(itemText))
  if (!item) throw new Error(`dropdown item not found | testId=${testId} text=${itemText}`)
  await item.trigger('click')
}

const EFFECT_LABEL: Record<string, string> = {
  Open: '开仓',
  Close: '平仓',
  CloseToday: '平今',
  CloseYesterday: '平昨',
}

/** 选中卖出方向（单选按钮：置 checked 后派发 change，触发 v-model） */
async function checkDirection(wrapper: VueWrapper, direction: 'buy' | 'sell'): Promise<void> {
  const radio = wrapper.get(`[data-test="order-ticket-direction-${direction}"]`)
  const input = radio.element as HTMLInputElement
  input.checked = true
  await radio.trigger('change')
}

/** 填一张合法的单（默认与快照里的 acc_a/rb2701 对齐） */
async function fillValidOrder(
  wrapper: VueWrapper,
  values: { price?: string; volume?: string; direction?: 'buy' | 'sell'; effect?: string } = {},
): Promise<void> {
  await selectDropdown(wrapper, 'order-ticket-account', '主账户')
  await wrapper.get('[data-test="order-ticket-instrument"]').setValue('rb2701')
  if (values.direction === 'sell') await checkDirection(wrapper, 'sell')
  if (values.effect) {
    await selectDropdown(wrapper, 'order-ticket-position-effect', EFFECT_LABEL[values.effect])
  }
  await wrapper.get('[data-test="order-ticket-price"]').setValue(values.price ?? '3512.5')
  await wrapper.get('[data-test="order-ticket-volume"]').setValue(values.volume ?? '2')
}

function submitButton(wrapper: VueWrapper) {
  return wrapper.get('[data-test="order-ticket-submit"]')
}

function toastMessages(): string[] {
  return useToastStore().items.map(item => item.message)
}

beforeEach(() => {
  setActivePinia(createPinia())
  runGateway()
  addAccount('acc_a', '主账户', 'Ready')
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

describe('表单字段与默认值（#554 AC：字段完整、默认值、无自动提交）', () => {
  it('七个字段齐全，方向默认买、开平默认开仓、策略标识默认 /manual、价格与数量为空', async () => {
    const wrapper = await mountPanel()
    for (const field of ['account', 'instrument', 'direction-buy', 'direction-sell',
      'position-effect', 'price', 'volume', 'strategy']) {
      expect(wrapper.find(`[data-test="order-ticket-${field}"]`).exists(), field).toBe(true)
    }
    expect((wrapper.get('[data-test="order-ticket-direction-buy"]').element as HTMLInputElement).checked)
      .toBe(true)
    expect(wrapper.get('[data-test="order-ticket-position-effect"]').text()).toContain('开仓')
    expect((wrapper.get('[data-test="order-ticket-strategy"]').element as HTMLInputElement).value)
      .toBe('/manual')
    expect((wrapper.get('[data-test="order-ticket-price"]').element as HTMLInputElement).value).toBe('')
    expect((wrapper.get('[data-test="order-ticket-volume"]').element as HTMLInputElement).value).toBe('')
  })

  it('打开面板不自动提交（没有任何请求）', async () => {
    await mountPanel()
    expect(tdApi.placeOrder).not.toHaveBeenCalled()
  })

  it('开平是显式四选（开仓/平仓/平今/平昨），且没有「自动」', async () => {
    const wrapper = await mountPanel()
    const root = wrapper.get('[data-test="order-ticket-position-effect"]')
    await root.get('button.ds-dropdown__trigger').trigger('click')
    const labels = root.findAll('.ds-dropdown__item').map(item => item.text())
    expect(labels).toEqual(['开仓', '平仓', '平今', '平昨'])
    expect(labels).not.toContain('自动')
  })

  it('行情数据未接入：涨停/卖一/最新/买一/跌停五格都是占位「—」，不编造数值', async () => {
    const wrapper = await mountPanel()
    expect(wrapper.find('[data-test="order-ticket-quotes"]').exists()).toBe(true)
    for (const key of ['limit-up', 'ask', 'last', 'bid', 'limit-down']) {
      expect(wrapper.get(`[data-test="order-ticket-quote-${key}"]`).text(), key).toBe('—')
    }
    // 占位说明只在 title 里（不占版面）
    expect(wrapper.get('[data-test="order-ticket-quotes"]').attributes('title')).toBeTruthy()
  })
})

describe('终端式逐行布局（#554 用户第二轮验收：参考交易终端截图）', () => {
  it('行序为 账户/策略ID/合约/买卖/开平/数量/价格（左标签 + 右控件），行情梯同序五行', async () => {
    const wrapper = await mountPanel()
    expect(wrapper.findAll('.order-ticket__label').map(node => node.text()))
      .toEqual(['账户', '策略ID', '合约', '买卖', '开平', '数量', '价格'])
    // 行情梯五格与「合约…价格」五行一一对应（顺序即视觉顺序）
    expect(wrapper.get('[data-test="order-ticket-quotes"]').findAll('.order-ticket__quote-label')
      .map(node => node.text())).toEqual(['涨停', '卖一', '最新', '买一', '跌停'])
  })

  it('源文本守卫：三列网格与「标签列=1 / 控件列=2 / 行情梯跨 3..7 行」的落位约定', () => {
    // jsdom 不算样式，只能钉源文本：删掉显式列位或 grid-row 跨行，测试即红（守上一轮
    // 「控件漂到行情列」的回归）。
    const source = readFileSync(
      join(dirname(fileURLToPath(import.meta.url)), '..', 'OrderTicketPanel.vue'),
      'utf8',
    )
    const block = (selector: string): string => {
      const start = source.indexOf(selector)
      expect(start, selector).toBeGreaterThan(-1)
      return source.slice(start, source.indexOf('}', start))
    }
    expect(block('.order-ticket__grid {')).toContain('grid-template-columns: max-content minmax(0, 1fr) max-content')
    expect(block('.order-ticket__label {')).toContain('grid-column: 1')
    expect(block('.order-ticket__control {')).toContain('grid-column: 2')
    expect(block('.order-ticket__quotes {')).toContain('grid-row: 3 / span 5')
  })
})

describe('账户下拉（#554 AC + 用户验收：未就绪账户一并列出、标原因、不可选）', () => {
  it('就绪账户可选；未就绪账户作为禁用项展示并带原因', async () => {
    addAccount('acc_b', '备用账户', 'Idle')
    const wrapper = await mountPanel()

    const root = wrapper.get('[data-test="order-ticket-account"]')
    await root.get('button.ds-dropdown__trigger').trigger('click')
    const items = root.findAll('.ds-dropdown__item')
    const labels = items.map(item => item.text())
    expect(labels).toContain('主账户')
    expect(labels).toContain('备用账户（未登录）')

    const unavailable = items.find(item => item.text().includes('备用账户'))!
    expect(unavailable.attributes('disabled')).toBeDefined()
    expect(unavailable.attributes('aria-disabled')).toBe('true')
  })

  it('点击未就绪账户不产生选中（仍是「请选择账户」）；点击就绪账户才选中', async () => {
    addAccount('acc_b', '备用账户', 'Idle')
    const wrapper = await mountPanel()
    const root = wrapper.get('[data-test="order-ticket-account"]')

    await root.get('button.ds-dropdown__trigger').trigger('click')
    await root.findAll('.ds-dropdown__item').find(item => item.text().includes('备用账户'))!.trigger('click')
    expect(root.text()).toContain('请选择账户')

    await root.get('button.ds-dropdown__trigger').trigger('click')
    await root.findAll('.ds-dropdown__item').find(item => item.text().includes('主账户'))!.trigger('click')
    expect(root.text()).toContain('主账户')
  })

  it('没有就绪账户时不可提交（下拉仍列出账户及其原因）', async () => {
    const accounts = useTdAccountsStore()
    accounts.registry = []
    accounts.statuses = {}
    const wrapper = await mountPanel()
    expect(submitButton(wrapper).attributes('disabled')).toBeDefined()
  })
})

describe('合约/交易所/策略候选（#554 AC）', () => {
  it('合约可手输，候选来自持仓与委托中出现过的合约', async () => {
    const wrapper = await mountPanel()
    const input = wrapper.get('[data-test="order-ticket-instrument"]')
    expect(input.element.tagName).toBe('INPUT')
    expect(input.attributes('type')).toBe('text')

    const datalistId = input.attributes('list')
    const candidates = wrapper.find(`#${datalistId}`).findAll('option').map(option => option.attributes('value'))
    expect(candidates).toEqual(['ag2701', 'cu2701', 'rb2701'])
  })

  it('合约旁展示交易所（由持仓/委托行推断；未知合约显示占位「—」）', async () => {
    const wrapper = await mountPanel()
    expect(wrapper.get('[data-test="order-ticket-exchange-value"]').text()).toBe('—')

    await wrapper.get('[data-test="order-ticket-instrument"]').setValue('rb2701')
    expect(wrapper.get('[data-test="order-ticket-exchange-value"]').text()).toBe('SHFE')

    await wrapper.get('[data-test="order-ticket-instrument"]').setValue('zz9999')
    expect(wrapper.get('[data-test="order-ticket-exchange-value"]').text()).toBe('—')
  })

  it('交易所 chip 有可访问名（重构后仍需读屏可懂）', async () => {
    const wrapper = await mountPanel()
    expect(wrapper.get('[data-test="order-ticket-exchange"]').text()).toContain('交易所')
  })

  it('策略 ID 可手输合法 ID，候选只来自运行中策略进程', async () => {
    const process = useProcessStore()
    process.applyProcessConfig({
      dztd_ctp: nonStrategyConfig(),
      stg_demo: strategyConfig(),
      stg_stopped: strategyConfig(),
    })
    process.statuses = {
      ...process.statuses,
      stg_demo: { name: 'stg_demo', state: 'Running', pid: 200 },
      stg_stopped: { name: 'stg_stopped', state: 'Stopped', pid: 0 },
    }
    const wrapper = await mountPanel()
    const input = wrapper.get('[data-test="order-ticket-strategy"]')
    const datalistId = input.attributes('list')
    const candidates = wrapper.find(`#${datalistId}`).findAll('option').map(option => option.attributes('value'))
    expect(candidates).toEqual(['stg_demo'])

    await input.setValue('stg_demo')
    // 已注册精确命中：不显示未匹配提示
    expect(wrapper.find('[data-test="order-ticket-strategy-notice"]').exists()).toBe(false)
    await fillValidOrder(wrapper)
    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    // 合法策略 ID 原样提交（已注册精确命中；候选只列运行中策略，手输不限于候选）
    expect(vi.mocked(tdApi.placeOrder).mock.calls[0][0].strategy_id).toBe('stg_demo')
  })

  it('策略标识的副作用提示保留在 title（用户验收要求去掉常驻小字）', async () => {
    const wrapper = await mountPanel()
    expect(wrapper.get('[data-test="order-ticket-strategy"]').element.parentElement!.getAttribute('title'))
      .toContain('以某个策略 ID 下单，会让该策略进程收到这笔它没下的委托回报')
  })

  it('提示对键盘/读屏可达：aria-describedby 指向视觉隐藏文案，不只靠 title', async () => {
    const wrapper = await mountPanel()
    const strategy = wrapper.get('[data-test="order-ticket-strategy"]')
    const describedBy = strategy.attributes('aria-describedby')!
    expect(describedBy).toBeTruthy()
    expect(wrapper.get(`#${describedBy}`).text()).toContain('以某个策略 ID 下单，会让该策略进程收到这笔它没下的委托回报')

    const quotes = wrapper.get('[data-test="order-ticket-quotes"]')
    const quotesHintId = quotes.attributes('aria-describedby')!
    expect(quotesHintId).toBeTruthy()
    expect(wrapper.get(`#${quotesHintId}`).text()).toContain('本系统未接入行情数据')
  })
})

describe('策略 ID 规则 / 规范化 / 即时提示（#1309，ADR 0100）', () => {
  it('默认 /manual 不显示未匹配提示', async () => {
    const wrapper = await mountPanel()
    expect((wrapper.get('[data-test="order-ticket-strategy"]').element as HTMLInputElement).value)
      .toBe('/manual')
    expect(wrapper.find('[data-test="order-ticket-strategy-notice"]').exists()).toBe(false)
  })

  it('未注册的合法策略 ID：显示精确提示、仍可提交、body 原样', async () => {
    const wrapper = await mountPanel()
    const input = wrapper.get('[data-test="order-ticket-strategy"]')
    await input.setValue('Ghost_1')

    const notice = wrapper.get('[data-test="order-ticket-strategy-notice"]')
    expect(notice.text()).toBe('未匹配到已注册策略，将按原样归属')
    expect(notice.attributes('role')).toBe('status')

    await fillValidOrder(wrapper)
    expect(submitButton(wrapper).attributes('disabled')).toBeUndefined()
    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    await flushPromises()
    expect(vi.mocked(tdApi.placeOrder).mock.calls[0][0].strategy_id).toBe('Ghost_1')
  })

  it('已注册策略（含非 Running）的大小写变体：不显示提示，提交注册表规范 ID', async () => {
    const process = useProcessStore()
    process.applyProcessConfig({
      dztd_ctp: nonStrategyConfig(),
      demo_0: strategyConfig(),
    })
    process.statuses = {
      ...process.statuses,
      demo_0: { name: 'demo_0', state: 'Stopped', pid: 0 },
    }
    const wrapper = await mountPanel()
    const input = wrapper.get('[data-test="order-ticket-strategy"]')
    // 已注册但不运行：不进入运行中候选，仍参与大小写规范化
    const candidates = wrapper.find(`#${input.attributes('list')}`).findAll('option')
      .map(option => option.attributes('value'))
    expect(candidates).toEqual([])

    await input.setValue('Demo_0')
    expect(wrapper.find('[data-test="order-ticket-strategy-notice"]').exists()).toBe(false)

    await fillValidOrder(wrapper)
    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    await flushPromises()
    expect(vi.mocked(tdApi.placeOrder).mock.calls[0][0].strategy_id).toBe('demo_0')
  })

  it('非法保留值 /external：显示校验错误、提交按钮禁用、不发请求、不显示未匹配提示', async () => {
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    expect(submitButton(wrapper).attributes('disabled')).toBeUndefined()

    await wrapper.get('[data-test="order-ticket-strategy"]').setValue('/external')
    expect(submitButton(wrapper).attributes('disabled')).toBeDefined()
    const validation = wrapper.get('[data-test="order-ticket-validation"]').text()
    expect(validation).toContain('策略ID')
    expect(validation).toContain('/manual')
    expect(wrapper.find('[data-test="order-ticket-strategy-notice"]').exists()).toBe(false)

    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    await flushPromises()
    expect(tdApi.placeOrder).not.toHaveBeenCalled()
  })

  it('清空策略输入：提交 body 为 /manual，且不显示提示', async () => {
    const wrapper = await mountPanel()
    await wrapper.get('[data-test="order-ticket-strategy"]').setValue('')
    await fillValidOrder(wrapper)
    expect(wrapper.find('[data-test="order-ticket-strategy-notice"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="order-ticket-validation"]').exists()).toBe(false)

    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    await flushPromises()
    expect(vi.mocked(tdApi.placeOrder).mock.calls[0][0].strategy_id).toBe('/manual')
  })

  it('提交失败 invalid_strategy_id → toast 给出策略 ID 非法文案', async () => {
    vi.mocked(tdApi.placeOrder).mockRejectedValue(
      new ApiError(400, { error: 'invalid strategy id', code: 'invalid_strategy_id' }),
    )
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    await flushPromises()
    expect(toastMessages()).toContain('策略ID 非法，请检查后重新提交')
    expect(submitButton(wrapper).attributes('disabled')).toBeUndefined()
  })
})

describe('方向红绿单选与提交按钮（用户 8080 验收要求）', () => {
  it('提交按钮的配色类跟随方向（买/卖两类互斥）', async () => {
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    expect(submitButton(wrapper).classes()).toContain('order-ticket__submit--buy')

    await checkDirection(wrapper, 'sell')
    expect(submitButton(wrapper).classes()).toContain('order-ticket__submit--sell')
    expect(submitButton(wrapper).text()).toBe('卖出开仓 2 手')
  })

  it('买入/卖出单选按钮带方向修饰类（颜色由 scoped 样式挂在这两个类上）', async () => {
    const wrapper = await mountPanel()
    const buyLabel = wrapper.get('[data-test="order-ticket-direction-buy"]').element.closest('label')!
    const sellLabel = wrapper.get('[data-test="order-ticket-direction-sell"]').element.closest('label')!
    expect(buyLabel.className).toContain('order-ticket__direction--buy')
    expect(sellLabel.className).toContain('order-ticket__direction--sell')
  })

  it('源文本守卫：买=rise、卖=fall 的色值映射（jsdom 不算层叠，只能钉源文本）', () => {
    const source = readFileSync(
      join(dirname(fileURLToPath(import.meta.url)), '..', 'OrderTicketPanel.vue'),
      'utf8',
    )
    const block = (selector: string): string => {
      const start = source.indexOf(selector)
      expect(start, selector).toBeGreaterThan(-1)
      return source.slice(start, source.indexOf('}', start))
    }
    // 方向标签常驻红绿
    expect(block('.order-ticket__direction--buy .order-ticket__direction-label'))
      .toContain('var(--color-rise)')
    expect(block('.order-ticket__direction--sell .order-ticket__direction-label'))
      .toContain('var(--color-fall)')
    // 提交按钮实心底跟随方向
    expect(block('.order-ticket__submit--buy {')).toContain('var(--color-rise)')
    expect(block('.order-ticket__submit--sell {')).toContain('var(--color-fall)')
  })
})

describe('字段校验（#554 AC：价格/手数非法不可提交）', () => {
  it('空表单提交按钮禁用', async () => {
    const wrapper = await mountPanel()
    expect(submitButton(wrapper).attributes('disabled')).toBeDefined()
  })

  it('价格非法或手数非正整数 → 按钮禁用并给出原因（只在动过表单后显示）', async () => {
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

  it('提交按钮文案 = 动作摘要（方向+开平+手数）', async () => {
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper, { direction: 'sell', effect: 'CloseToday', volume: '5' })
    expect(submitButton(wrapper).text()).toBe('卖出平今 5 手')
  })
})

describe('提交与等待态（#554 AC + 契约 webui-ws §5 第 17 条）', () => {
  it('提交请求体符合契约，成功后进入等待态、委托编号进常驻结果行、表单内容保留', async () => {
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
    expect(submitButton(wrapper).attributes('disabled')).toBeDefined()
    expect(submitButton(wrapper).text()).toBe('提交中…')
    // 委托编号是要留存/核对的信息 → 常驻行内结果行（ADR 0080 决策 4），不再是瞬态 toast
    const result = wrapper.get('[data-test="order-ticket-result"]')
    expect(result.text()).toBe('已提交，委托编号 42')
    expect(result.attributes('role')).toBe('status')
    expect(toastMessages()).not.toContain('已提交，委托编号 42')
    // 表单内容保留（便于连续下几笔相似的单）
    expect((wrapper.get('[data-test="order-ticket-price"]').element as HTMLInputElement).value).toBe('3512.5')
    expect((wrapper.get('[data-test="order-ticket-volume"]').element as HTMLInputElement).value).toBe('3')
  })

  it('收到同一 order_id 的回报后退出等待态；ORDER_REPORT 不自行 toast（ADR 0098）', async () => {
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    await flushPromises()
    expect(submitButton(wrapper).attributes('disabled')).toBeDefined()

    notifyOrderTicketReport(order({ order_id: 42, status: 'NotTraded' }))
    await nextTick()

    expect(submitButton(wrapper).attributes('disabled')).toBeUndefined()
    expect(toastMessages()).toEqual([])
  })

  it('别的 order_id 的回报不清等待态（只关联自己那笔）', async () => {
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    await flushPromises()

    notifyOrderTicketReport(order({ order_id: 7, status: 'NotTraded' }))
    await nextTick()

    expect(submitButton(wrapper).attributes('disabled')).toBeDefined()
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

  it('超时退出等待并提示未确认，不得判定为失败，表单保留', async () => {
    vi.useFakeTimers()
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    await flushPromises()
    expect(submitButton(wrapper).attributes('disabled')).toBeDefined()

    await vi.advanceTimersByTimeAsync(ORDER_TICKET_REPORT_TIMEOUT_MS)
    await nextTick()

    expect(submitButton(wrapper).attributes('disabled')).toBeUndefined()
    expect(toastMessages()).toContain(ORDER_TICKET_REPORT_TIMEOUT_TEXT)
    expect(toastMessages().some(message => message.includes('失败'))).toBe(false)
    expect((wrapper.get('[data-test="order-ticket-volume"]').element as HTMLInputElement).value).toBe('2')
  })

  it('柜台/网关拒单的回报只收口等待态，不派生本地 toast（ADR 0098 / #1311）', async () => {
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    await flushPromises()

    notifyOrderTicketReport(order({ order_id: 42, status: 'Rejected', remark: '平今仓位不足' }))
    await nextTick()

    expect(submitButton(wrapper).attributes('disabled')).toBeUndefined()
    // 拒单是数据事实（委托列表是权威）；用户可见失败提示只来自 NOTIFY_UI，不再由 remark 现拼 toast
    expect(toastMessages()).toEqual([])
  })

  it('超时之后迟到的拒单回报只收口等待态，不补发派生 toast', async () => {
    vi.useFakeTimers()
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    await flushPromises()

    await vi.advanceTimersByTimeAsync(ORDER_TICKET_REPORT_TIMEOUT_MS)
    await nextTick()
    expect(toastMessages()).toEqual([ORDER_TICKET_REPORT_TIMEOUT_TEXT])

    notifyOrderTicketReport(order({ order_id: 42, status: 'Rejected', remark: '平今仓位不足' }))
    await nextTick()
    expect(toastMessages()).toEqual([ORDER_TICKET_REPORT_TIMEOUT_TEXT])
  })

  it('同一笔 CTP 拒单：NOTIFY_UI 一条常驻 toast，ORDER_REPORT 不再追加，无双 toast（ADR 0098）', async () => {
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    await flushPromises()

    const notice = '下单被拒：账户 主账户 合约 rb2701 订单引用 42：错误码 31：平今仓位不足'
    useNotifyStore().push(notice, 'td', 'warning', true)
    await nextTick()
    expect(toastMessages()).toEqual([notice])

    notifyOrderTicketReport(order({ order_id: 42, status: 'Rejected', remark: '平今仓位不足' }))
    await nextTick()

    expect(submitButton(wrapper).attributes('disabled')).toBeUndefined()
    expect(toastMessages()).toEqual([notice])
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
    // 回报先到：不产生「已提交」结果行（只可能在收口前写入，这里断言不出现）。
    // 断言的是**结果行节点**而不是 toast——成功回执已不走 toast，断言 toast 会恒真。
    expect(wrapper.find('[data-test="order-ticket-result"]').exists()).toBe(false)
  })

  it('提交失败（账户离线）立刻退出等待并给出可读原因（toast）', async () => {
    vi.mocked(tdApi.placeOrder).mockRejectedValue(
      new ApiError(409, { error: 'account offline', code: 'account_offline' }),
    )
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    await wrapper.get('[data-test="order-ticket"]').trigger('submit')
    await flushPromises()

    expect(submitButton(wrapper).attributes('disabled')).toBeUndefined()
    expect(toastMessages()).toContain('交易账户未就绪（未登录或离线）')
    // 失败不清空用户输入
    expect((wrapper.get('[data-test="order-ticket-price"]').element as HTMLInputElement).value).toBe('3512.5')
  })

  it('字段内按 Enter 不会隐式提交（真实委托只能走按钮）', async () => {
    const wrapper = await mountPanel()
    await fillValidOrder(wrapper)
    expect(submitButton(wrapper).attributes('disabled')).toBeUndefined()

    const price = wrapper.get('[data-test="order-ticket-price"]').element as HTMLInputElement
    const enter = new KeyboardEvent('keydown', { key: 'Enter', bubbles: true, cancelable: true })
    price.dispatchEvent(enter)

    expect(enter.defaultPrevented).toBe(true)
    expect(tdApi.placeOrder).not.toHaveBeenCalled()
  })
})

describe('预填（#554 AC：双击持仓行只填表、不自动提交）', () => {
  it('预填方向/数量/开平/合约，价格留空，且不自动提交', async () => {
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
    expect((wrapper.get('[data-test="order-ticket-direction-sell"]').element as HTMLInputElement).checked)
      .toBe(true)
    expect(wrapper.get('[data-test="order-ticket-position-effect"]').text()).toContain('平仓')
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

describe('候选来源不依赖页面级 store（#554 AC：不订阅交易推送、不复用页面级 store）', () => {
  it('页面级持仓 store 收到推送不改变面板候选（候选只来自自己的 REST 拉取）', async () => {
    const wrapper = await mountPanel()
    const listId = wrapper.get('[data-test="order-ticket-instrument"]').attributes('list')
    expect(wrapper.find(`#${listId}`).findAll('option').map(option => option.attributes('value')))
      .toEqual(['ag2701', 'cu2701', 'rb2701'])

    // 页面级 store 收到一条 WS 推送（新合约）：面板若复用它，候选里就会多出 zz9999
    useTdPositionsStore().applyPositionEvent(position({ instrument_id: 'zz9999', seq: 99 }))
    await nextTick()
    expect(useTdPositionsStore().rows).toHaveLength(1)
    expect(wrapper.find(`#${listId}`).findAll('option').map(option => option.attributes('value')))
      .toEqual(['ag2701', 'cu2701', 'rb2701'])
  })
})

// #1119 下单板禁选（DESIGN.md「Order ticket → Text selection is off, editing is on」）：
// jsdom 不计算 scoped 样式，规则形态只能对 SFC 的 <style scoped> 做文本/AST 断言。
// 锁五件事：
//   1. 面板根 `.order-ticket` 禁用文本选择（含 -webkit-），并抑制非编辑区长按调用菜单；
//   2. input / textarea / select / [contenteditable] 恢复 user-select: text 与默认 callout；
//   3. 所有选择规则都必须以 `.order-ticket` 为根（不得写成全局裸规则波及其它浮窗/模态）；
//   4. `-webkit-touch-callout: none` 只出现在面板根，编辑区恢复为 default；
//   5. 反向自证：未收进 `.order-ticket` 的规则被判红。
const ORDER_TICKET_SFC_PATH = join(dirname(fileURLToPath(import.meta.url)), '..', 'OrderTicketPanel.vue')
const orderTicketSfcSource = readFileSync(ORDER_TICKET_SFC_PATH, 'utf8')
const orderTicketStyleSource = /<style\b[^>]*>([\s\S]*?)<\/style>/.exec(orderTicketSfcSource)?.[1] ?? ''
const orderTicketStyleRoot = postcss.parse(orderTicketStyleSource, { from: ORDER_TICKET_SFC_PATH })

function styleRulesWithSelector(root: Root, selector: string): Rule[] {
  const out: Rule[] = []
  root.walkRules((rule) => {
    if ((rule.selectors ?? []).map((s) => s.trim()).includes(selector)) out.push(rule)
  })
  return out
}

function styleRuleDecl(rule: Rule, prop: string): string | undefined {
  let value: string | undefined
  rule.walkDecls((decl) => {
    if (decl.prop.trim().toLowerCase() === prop) value = decl.value.trim()
  })
  return value
}

/** 声明了选择/长按相关属性（含 -webkit- 前缀）却未以 .order-ticket 为根的选择器 */
function unrootedSelectionSelectors(root: Root): string[] {
  const offenders: string[] = []
  root.walkRules((rule) => {
    let selectionRelated = false
    rule.walkDecls(/^(-webkit-)?(?:user-select|touch-callout)$/, () => {
      selectionRelated = true
    })
    if (!selectionRelated) return
    for (const selector of rule.selectors ?? []) {
      const trimmed = selector.trim()
      if (!trimmed.startsWith('.order-ticket')) offenders.push(trimmed)
    }
  })
  return offenders
}

describe('#1119 下单板禁选（仅 .order-ticket 作用域，编辑区可选中）', () => {
  it('面板根禁用文本选择（含 -webkit-）并抑制非编辑区长按调用菜单', () => {
    const rules = styleRulesWithSelector(orderTicketStyleRoot, '.order-ticket')
    expect(rules.length, '缺少 .order-ticket 根规则').toBeGreaterThan(0)
    const rootRule = rules[0]
    expect(styleRuleDecl(rootRule, 'user-select')).toBe('none')
    expect(styleRuleDecl(rootRule, '-webkit-user-select')).toBe('none')
    expect(styleRuleDecl(rootRule, '-webkit-touch-callout')).toBe('none')
  })

  it('input / textarea / select / [contenteditable] 恢复 user-select: text 与默认长按菜单', () => {
    for (const selector of [
      '.order-ticket input',
      '.order-ticket textarea',
      '.order-ticket select',
      '.order-ticket [contenteditable]',
    ]) {
      const rules = styleRulesWithSelector(orderTicketStyleRoot, selector)
      expect(rules.length, `缺少恢复规则 ${selector}`).toBeGreaterThan(0)
      const rule = rules[rules.length - 1]
      expect(styleRuleDecl(rule, 'user-select'), `${selector} 未恢复 user-select: text`).toBe('text')
      expect(styleRuleDecl(rule, '-webkit-user-select'), `${selector} 未恢复 -webkit-user-select: text`).toBe('text')
      expect(styleRuleDecl(rule, '-webkit-touch-callout'), `${selector} 未恢复默认长按菜单`).toBe('default')
    }
  })

  it('规则局限于 .order-ticket：不存在未收进面板根的 user-select / touch-callout 规则', () => {
    const offenders = unrootedSelectionSelectors(orderTicketStyleRoot)
    expect(offenders, `存在未收进 .order-ticket 的禁选/长按规则：\n${offenders.join('\n')}`).toEqual([])
  })

  it('长按调用菜单只在面板根抑制，编辑区恢复 default', () => {
    const suppressing: string[] = []
    orderTicketStyleRoot.walkRules((rule) => {
      rule.walkDecls('-webkit-touch-callout', (decl) => {
        if (decl.value.trim() === 'none') {
          for (const selector of rule.selectors ?? []) suppressing.push(selector.trim())
        }
      })
    })
    expect(suppressing).toEqual(['.order-ticket'])
  })

  it('反向自证：未收进 .order-ticket 的禁选规则被判红，合规样例判绿', () => {
    const bad = postcss.parse(`
      .other-window { user-select: none; -webkit-user-select: none; }
      input { -webkit-touch-callout: default; }
      .order-ticket { -webkit-touch-callout: none; }
    `)
    expect(unrootedSelectionSelectors(bad)).toEqual(['.other-window', 'input'])

    const good = postcss.parse(`
      .order-ticket { user-select: none; -webkit-user-select: none; -webkit-touch-callout: none; }
      .order-ticket input, .order-ticket textarea { user-select: text; -webkit-user-select: text; -webkit-touch-callout: default; }
    `)
    expect(unrootedSelectionSelectors(good)).toEqual([])
  })
})
