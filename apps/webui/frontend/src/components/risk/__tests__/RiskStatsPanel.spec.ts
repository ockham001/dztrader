import { describe, it, expect, beforeEach, vi } from 'vitest'
import { mount } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import RiskStatsPanel from '../RiskStatsPanel.vue'
import { useTdRiskStatsStore } from '@/stores/tdRiskStats'
import { useTdStatsStore } from '@/stores/tdStats'
import type { TdRiskStatsCounters } from '@/types/api'

// 面板是纯展示层：数据由 store 提供，测试直接写 store 状态（不 mock API）。
vi.mock('@/api/td', () => ({ tdApi: {} }))

function counters(overrides: Partial<TdRiskStatsCounters> = {}): TdRiskStatsCounters {
  return {
    order_count: 5,
    cancel_count: 2,
    duplicate_open_count: 1,
    duplicate_close_count: 0,
    duplicate_cancel_count: 0,
    ...overrides,
  }
}

function riskStore() {
  return useTdRiskStatsStore()
}

/** 可用基线：1 个在线账户 + 五个计数 */
function seedAvailable(overrides: Partial<TdRiskStatsCounters> = {}): void {
  const values = counters(overrides)
  const store = riskStore()
  store.available = true
  store.degradedReason = null
  store.tradingDay = '20261204'
  store.onlineAccounts = ['acc_a']
  store.accounts = [{ account_id: 'acc_a', ...values }]
  store.totals = values
}

function mountPanel() {
  return mount(RiskStatsPanel)
}

describe('RiskStatsPanel · 报撤单统计与重复报单（S4/S5）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    localStorage.clear()
    vi.resetAllMocks()
  })

  it('报单笔数与撤单笔数是两个独立数字（S4 要分开截两张图）', () => {
    seedAvailable({ order_count: 5, cancel_count: 2 })
    const wrapper = mountPanel()

    expect(wrapper.find('[data-test="risk-order-count"]').text()).toBe('5')
    expect(wrapper.find('[data-test="risk-cancel-count"]').text()).toBe('2')
  })

  it('重复报单三类分别展示（S5 要三张截图）', () => {
    seedAvailable({ duplicate_open_count: 3, duplicate_close_count: 1, duplicate_cancel_count: 2 })
    const wrapper = mountPanel()

    expect(wrapper.find('[data-test="risk-dup-open"]').text()).toBe('3')
    expect(wrapper.find('[data-test="risk-dup-close"]').text()).toBe('1')
    expect(wrapper.find('[data-test="risk-dup-cancel"]').text()).toBe('2')
  })

  it('两个计数口径都有明确标注：报文数（合规）与委托数（父单）并存', () => {
    seedAvailable({ order_count: 3 })
    const stats = useTdStatsStore()
    stats.values = {
      total_orders: 1, total_volume: 1, unfilled_orders: 0, unfilled_volume: 0,
    }
    const wrapper = mountPanel()

    const caliber = wrapper.find('[data-test="risk-stats-caliber"]').text()
    expect(caliber).toContain('报文数')
    expect(caliber).toContain('委托数')
    // 父单口径的实际值：同一页面上两个口径并存（1 vs 3），不隐藏其中一个
    expect(caliber).toContain('1')
    expect(caliber).toContain('不是日终批量')
  })

  it('在线账户明细逐户展示五个计数', () => {
    seedAvailable()
    riskStore().accounts = [
      { account_id: 'acc_a', ...counters({ order_count: 4 }) },
      { account_id: 'acc_b', ...counters({ order_count: 7, cancel_count: 1 }) },
    ]
    riskStore().totals = counters({ order_count: 11, cancel_count: 3 })
    const wrapper = mountPanel()

    const rowA = wrapper.find('[data-test="risk-account-row-acc_a"]')
    expect(rowA.exists()).toBe(true)
    expect(rowA.text()).toContain('4')
    expect(wrapper.find('[data-test="risk-account-row-acc_b"]').text()).toContain('7')
  })

  it('首屏（还没拉到基线）显示加载中，不把「未知」说成「无在线账户」', () => {
    // store 初始态：available=true、onlineAccounts=[]、totals=null
    const wrapper = mountPanel()

    expect(wrapper.find('[data-test="risk-stats-pending"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="risk-stats-no-account"]').exists()).toBe(false)
  })

  it('传输失败：显示重试提示（原始错误放 title 供排障，不静默空白）', () => {
    seedAvailable()
    riskStore().error = 'network down'
    const wrapper = mountPanel()

    const error = wrapper.find('[data-test="risk-stats-error"]')
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('正在自动重试')
    expect(error.attributes('title')).toBe('network down')
    // 保留旧值并不清成 0（error 与降级是不同的展示面）
    expect(wrapper.find('[data-test="risk-order-count"]').text()).toBe('5')
  })

  it('降级：显示统一降级文案，不显示 0 冒充数据', () => {
    riskStore().available = false
    riskStore().degradedReason = 'not_ready'
    riskStore().totals = counters()
    const wrapper = mountPanel()

    expect(wrapper.find('[data-test="risk-stats-degraded"]').text()).toContain('暂不可用')
    expect(wrapper.find('[data-test="risk-order-count"]').exists()).toBe(false)
  })

  it('有在线账户但无任何合规上报：计数显示占位而不是 0（不用 0 冒充数据）', () => {
    const store = riskStore()
    store.available = true
    store.tradingDay = '20261204'
    store.onlineAccounts = ['acc_a']
    store.accounts = []
    store.totals = counters({
      order_count: 0, cancel_count: 0, duplicate_open_count: 0,
      duplicate_close_count: 0, duplicate_cancel_count: 0,
    })
    const wrapper = mountPanel()

    expect(wrapper.find('[data-test="risk-order-count"]').text()).toBe('—')
    expect(wrapper.find('[data-test="risk-cancel-count"]').text()).toBe('—')
    expect(wrapper.find('[data-test="risk-stats-awaiting"]').exists()).toBe(true)
  })

  it('无在线账户：显示空态而不是 0', () => {
    const store = riskStore()
    store.available = true
    store.tradingDay = null
    store.onlineAccounts = []
    store.accounts = []
    store.totals = counters({
      order_count: 0, cancel_count: 0, duplicate_open_count: 0,
      duplicate_close_count: 0, duplicate_cancel_count: 0,
    })
    const wrapper = mountPanel()

    expect(wrapper.find('[data-test="risk-stats-no-account"]').text()).toContain('无在线交易账户')
    expect(wrapper.find('[data-test="risk-order-count"]').exists()).toBe(false)
  })
})

// #1179：报撤单统计账户表接入共享列宽引擎（S2 接缝：DOM / inline style / aria / title / localStorage）。
// 本地键无用户后缀（本 spec 未登录，auth.user 为 null → 回退无后缀键）。
describe('RiskStatsPanel · 列宽接入共享列宽引擎（#1179）', () => {
  const STATE_KEY = 'dztrader:table-column-state:v1'
  const PAGE = 'risk:stats-accounts'
  const LONG_ACCOUNT = 'x'.repeat(90)

  function headWidths(wrapper: ReturnType<typeof mountPanel>): string[] {
    return wrapper.findAll('thead th').map(th => (th.element as HTMLElement).style.width)
  }

  function rowWidths(wrapper: ReturnType<typeof mountPanel>): string[] {
    return wrapper.find('[data-test="risk-account-row-acc_a"]')
      .findAll('td')
      .map(td => (td.element as HTMLElement).style.width)
  }

  function storedWidths(): Record<string, number> | undefined {
    const raw = localStorage.getItem(STATE_KEY)
    if (raw === null) return undefined
    const map = JSON.parse(raw) as Record<string, { widths?: Record<string, number> }>
    return map[PAGE]?.widths
  }

  beforeEach(() => {
    setActivePinia(createPinia())
    localStorage.clear()
    vi.resetAllMocks()
  })

  it('默认自适应宽度：账户 170（text 基线 150 + 20）、五个数字列 116（integer 96 + 20）；表头与数据格同源', () => {
    seedAvailable()
    const wrapper = mountPanel()
    expect(headWidths(wrapper)).toEqual(['170px', '116px', '116px', '116px', '116px', '116px'])
    expect(rowWidths(wrapper)).toEqual(['170px', '116px', '116px', '116px', '116px', '116px'])
    // 六列全部可调：共享手柄 aria-valuenow 与列宽同源
    expect(wrapper.find('[data-test="risk-stats-resize-account"]').attributes('aria-valuenow')).toBe('170')
    expect(wrapper.find('[data-test="risk-stats-resize-order"]').attributes('aria-valuenow')).toBe('116')
    expect(wrapper.findAll('thead th [role="separator"]')).toHaveLength(6)
    // 既有 class / data-test 保留
    expect(wrapper.findAll('thead th.risk-stats__col-num')).toHaveLength(5)
    expect(wrapper.find('[data-test="risk-account-row-acc_a"] .risk-stats__num-cell').exists()).toBe(true)
  })

  it('超 640 封顶 + title：长账户名 640px、该格 title 全文、内层 max-width 620px；短数字格无 title', () => {
    const store = riskStore()
    const values = counters()
    store.available = true
    store.degradedReason = null
    store.tradingDay = '20261204'
    store.onlineAccounts = [LONG_ACCOUNT]
    store.accounts = [{ account_id: LONG_ACCOUNT, ...values }]
    store.totals = values
    const wrapper = mountPanel()

    expect(headWidths(wrapper)).toEqual(['640px', '116px', '116px', '116px', '116px', '116px'])
    const row = wrapper.find(`[data-test="risk-account-row-${LONG_ACCOUNT}"]`)
    const accountTd = row.findAll('td')[0]
    expect(accountTd.attributes('title')).toBe(LONG_ACCOUNT)
    expect((accountTd.find('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe('620px')
    // 短数字格不截断 → 不挂 title
    expect(row.findAll('td')[1].attributes('title')).toBeUndefined()
  })

  it('键盘 ArrowRight/ArrowLeft：±16px、aria-valuenow 与 td 同步、落盘当前页条、夹 64–1200、重挂载仍生效', async () => {
    seedAvailable()
    const wrapper = mountPanel()
    const handle = wrapper.find('[data-test="risk-stats-resize-order"]')

    await handle.trigger('keydown', { key: 'ArrowRight' })
    expect(handle.attributes('aria-valuenow')).toBe('132')
    expect(headWidths(wrapper)[1]).toBe('132px')
    expect(rowWidths(wrapper)[1]).toBe('132px')
    expect(storedWidths()).toEqual({ order: 132 })

    await handle.trigger('keydown', { key: 'ArrowLeft' })
    expect(handle.attributes('aria-valuenow')).toBe('116')
    expect(rowWidths(wrapper)[1]).toBe('116px')
    expect(storedWidths()).toEqual({ order: 116 })

    // 连续触发夹 64–1200
    for (let i = 0; i < 10; i += 1) await handle.trigger('keydown', { key: 'ArrowLeft' })
    expect(handle.attributes('aria-valuenow')).toBe('64')
    expect(storedWidths()).toEqual({ order: 64 })
    for (let i = 0; i < 80; i += 1) await handle.trigger('keydown', { key: 'ArrowRight' })
    expect(handle.attributes('aria-valuenow')).toBe('1200')
    expect(storedWidths()).toEqual({ order: 1200 })

    // 重挂载后覆盖仍生效
    wrapper.unmount()
    const w2 = mountPanel()
    expect(headWidths(w2)[1]).toBe('1200px')
    expect(rowWidths(w2)[1]).toBe('1200px')
    expect(w2.find('[data-test="risk-stats-resize-order"]').attributes('aria-valuenow')).toBe('1200')
  })

  it('双击手柄重置：宽度回自适应 116px、页条 widths 清空该 key', async () => {
    seedAvailable()
    const wrapper = mountPanel()
    const handle = wrapper.find('[data-test="risk-stats-resize-order"]')
    await handle.trigger('keydown', { key: 'ArrowRight' })
    expect(headWidths(wrapper)[1]).toBe('132px')
    expect(storedWidths()).toEqual({ order: 132 })

    await handle.trigger('dblclick')
    expect(headWidths(wrapper)[1]).toBe('116px')
    expect(rowWidths(wrapper)[1]).toBe('116px')
    expect(handle.attributes('aria-valuenow')).toBe('116')
    expect(storedWidths()).toEqual({})
  })
})
