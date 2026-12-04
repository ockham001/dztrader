import { describe, it, expect, beforeEach, vi } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import RiskBatchCancelPanel from '../RiskBatchCancelPanel.vue'
import { tdApi } from '@/api/td'
import { ApiTimeoutError } from '@/api/client'
import { useAuthStore } from '@/stores/auth'
import { useTdAccountsStore } from '@/stores/tdAccounts'

vi.mock('@/api/td', () => ({
  tdApi: { batchCancel: vi.fn() },
}))

function loginAsAdmin(): void {
  useAuthStore().user = {
    id: 1, username: 'admin', display_name: 'Admin', email: 'a@x.com',
    role: 'admin', status: 'online', created_at: '2026-08-01',
  }
}

function loginAsUser(): void {
  useAuthStore().user = {
    id: 2, username: 'user', display_name: 'User', email: 'u@x.com',
    role: 'user', status: 'online', created_at: '2026-08-01',
  }
}

function seedAccounts(): void {
  const accounts = useTdAccountsStore()
  accounts.registry = [
    { account_id: 'acc_a', account_name: '账户 A', gateway: 'dztd_ctp', enabled: true },
    { account_id: 'acc_b', account_name: '账户 B', gateway: 'dztd_ctp', enabled: true },
  ]
  accounts.configs = {
    dztd_ctp: {
      qry_min_interval_ms: 1100,
      ext: {},
      accounts: [
        {
          account_id: 'acc_a',
          account_name: '账户 A',
          enabled: true,
          ext: { broker_id: '9999', password: '****' },
        },
        {
          account_id: 'acc_b',
          account_name: '账户 B',
          enabled: true,
          ext: { broker_id: '9999', password: '****' },
        },
      ],
    },
  }
}

function mountPanel() {
  return mount(RiskBatchCancelPanel)
}

describe('RiskBatchCancelPanel · 批量撤单入口与返回展示（S10）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    vi.mocked(tdApi.batchCancel).mockResolvedValue({
      matched: 4, accepted: 2, skipped: 2, failed: 0, leg_failed: 0,
    })
    loginAsAdmin()
    seedAccounts()
  })

  it('按账户 + 可选合约提交，结果区展示「已受理 n 笔 / 已跳过 m 笔（已结束，无需撤）」', async () => {
    const wrapper = mountPanel()

    await wrapper.find('[data-test="risk-batch-instrument"]').setValue('rb2701')
    await wrapper.find('[data-test="risk-batch-submit"]').trigger('click')
    await flushPromises()

    expect(tdApi.batchCancel).toHaveBeenCalledWith({
      account_id: 'acc_a',
      instrument_id: 'rb2701',
    })

    const result = wrapper.find('[data-test="risk-batch-result"]')
    expect(result.exists()).toBe(true)
    expect(result.text()).toContain('已受理 2 笔')
    expect(result.text()).toContain('已跳过 2 笔')
    expect(result.text()).toContain('已结束，无需撤')
    expect(result.text()).toContain('rb2701')
  })

  it('合约留空 = 该账户全部可撤委托（不传 instrument_id 字段）', async () => {
    const wrapper = mountPanel()

    await wrapper.find('[data-test="risk-batch-submit"]').trigger('click')
    await flushPromises()

    expect(tdApi.batchCancel).toHaveBeenCalledWith({ account_id: 'acc_a' })
    expect(wrapper.find('[data-test="risk-batch-result"]').text()).toContain('账户 A')
  })

  it('提交后修改 / 清空表单，结果区仍显示提交时冻结的范围（留证物不被改标）', async () => {
    const wrapper = mountPanel()
    const instrument = wrapper.find('[data-test="risk-batch-instrument"]')

    await instrument.setValue('rb2701')
    await wrapper.find('[data-test="risk-batch-submit"]').trigger('click')
    await flushPromises()
    expect(wrapper.find('[data-test="risk-batch-result"]').text()).toContain('rb2701')

    // 提交后改合约 / 清空：结果区是「已发生的这次操作」，不能跟着输入框漂移
    await instrument.setValue('IF2606')
    expect(wrapper.find('[data-test="risk-batch-result"]').text()).toContain('rb2701')
    expect(wrapper.find('[data-test="risk-batch-result"]').text()).not.toContain('IF2606')

    await instrument.setValue('')
    expect(wrapper.find('[data-test="risk-batch-result"]').text()).toContain('rb2701')
  })

  it('失败计数（failed / leg_failed）也展示，不藏起来', async () => {
    vi.mocked(tdApi.batchCancel).mockResolvedValue({
      matched: 3, accepted: 1, skipped: 1, failed: 1, leg_failed: 2,
    })
    const wrapper = mountPanel()

    await wrapper.find('[data-test="risk-batch-submit"]').trigger('click')
    await flushPromises()

    const text = wrapper.find('[data-test="risk-batch-result"]').text()
    expect(text).toContain('发送失败 1 笔')
    expect(text).toContain('失败 leg 2 条')
  })

  it('504（服务端等 td 计数超时）= 结果未确认，不说成失败、不自动重试', async () => {
    vi.mocked(tdApi.batchCancel).mockRejectedValue(
      Object.assign(new Error('timeout'), { status: 504 }))
    const wrapper = mountPanel()

    await wrapper.find('[data-test="risk-batch-submit"]').trigger('click')
    await flushPromises()

    const error = wrapper.find('[data-test="risk-batch-error"]')
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('未确认')
    expect(error.text()).not.toContain('失败')
    // 不自动重试：请求只发了一次
    expect(tdApi.batchCancel).toHaveBeenCalledTimes(1)
  })

  it('客户端超时（ApiTimeoutError，无 status）同样按「未确认」处理', async () => {
    vi.mocked(tdApi.batchCancel).mockRejectedValue(new ApiTimeoutError(10_000))
    const wrapper = mountPanel()

    await wrapper.find('[data-test="risk-batch-submit"]').trigger('click')
    await flushPromises()

    expect(wrapper.find('[data-test="risk-batch-error"]').text()).toContain('未确认')
  })

  it('文案说明 accepted 不等于已撤、部分成交也可撤、跳过是正常路径', () => {
    const wrapper = mountPanel()
    const explain = wrapper.find('[data-test="risk-batch-explain"]').text()
    expect(explain).toContain('不代表已撤')
    expect(explain).toContain('部分成交')
    expect(explain).toContain('跳过是正常路径')
  })

  it('非 admin：入口禁用（服务端 403 的界面层收敛）', () => {
    loginAsUser()
    const wrapper = mountPanel()
    expect(wrapper.find('[data-test="risk-batch-submit"]').attributes('disabled')).toBeDefined()
  })

  it('无交易账户：空态提示而不是可提交入口', () => {
    const accounts = useTdAccountsStore()
    accounts.registry = []
    accounts.configs = {}
    const wrapper = mountPanel()

    expect(wrapper.find('[data-test="risk-batch-no-account"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="risk-batch-submit"]').exists()).toBe(false)
  })
})
