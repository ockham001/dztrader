import { describe, it, expect, beforeEach, afterEach, vi } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import RiskView from '../RiskView.vue'
import { tdApi } from '@/api/td'

// 视图层职责：统一拉起三份基线（合规统计 / 父单统计 / 账户注册表）并在卸载时停掉轮询；
// 卡片各自的数据渲染由 components/risk/__tests__ 覆盖，这里只锁生命周期与页面骨架。
vi.mock('@/api/td', () => ({
  tdApi: {
    listAccounts: vi.fn(),
    getRiskStats: vi.fn(),
    getStats: vi.fn(),
  },
}))

function riskStatsResponse() {
  return {
    available: true as const,
    trading_day: '20261204',
    online_accounts: ['acc_a'],
    accounts: [{
      account_id: 'acc_a',
      order_count: 0,
      cancel_count: 0,
      duplicate_open_count: 0,
      duplicate_close_count: 0,
      duplicate_cancel_count: 0,
    }],
    totals: {
      order_count: 0,
      cancel_count: 0,
      duplicate_open_count: 0,
      duplicate_close_count: 0,
      duplicate_cancel_count: 0,
    },
  }
}

describe('RiskView · 页面骨架与 store 生命周期（#587）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.useFakeTimers()
    vi.resetAllMocks()
    vi.mocked(tdApi.listAccounts).mockResolvedValue({
      available: true,
      accounts: [{ account_id: 'acc_a', account_name: '账户 A', gateway: 'dztd_ctp', enabled: true }],
    })
    vi.mocked(tdApi.getRiskStats).mockResolvedValue(riskStatsResponse())
    vi.mocked(tdApi.getStats).mockResolvedValue({
      available: true,
      trading_day: '20261204',
      online_accounts: ['acc_a'],
      stats: { total_orders: 0, total_volume: 0, unfilled_orders: 0, unfilled_volume: 0 },
    })
  })
  afterEach(() => {
    vi.useRealTimers()
  })

  it('挂载即拉三份基线（合规统计 / 父单统计 / 账户注册表）', async () => {
    const wrapper = mount(RiskView)
    await flushPromises()

    expect(tdApi.getRiskStats).toHaveBeenCalledTimes(1)
    expect(tdApi.getStats).toHaveBeenCalledTimes(1)
    expect(tdApi.listAccounts).toHaveBeenCalledTimes(1)
    wrapper.unmount()
  })

  it('页面渲染四类留证物卡片（统计 / 阈值设置 / 越限预警 / 暂停 / 批量撤单）', async () => {
    const wrapper = mount(RiskView)
    await flushPromises()

    expect(wrapper.find('[data-test="risk-stats"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="risk-threshold-config"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="risk-alert-panel"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="risk-pause-panel"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="risk-batch-cancel-panel"]').exists()).toBe(true)
    wrapper.unmount()
  })

  it('卸载后停轮询：离开页面不再产生统计请求', async () => {
    const wrapper = mount(RiskView)
    await flushPromises()
    expect(tdApi.getRiskStats).toHaveBeenCalledTimes(1)

    wrapper.unmount()
    await vi.advanceTimersByTimeAsync(60_000)

    expect(tdApi.getRiskStats).toHaveBeenCalledTimes(1)
    expect(tdApi.getStats).toHaveBeenCalledTimes(1)
  })
})
