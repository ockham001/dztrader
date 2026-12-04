import { describe, it, expect, beforeEach, vi } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import RiskThresholdPanel from '../RiskThresholdPanel.vue'
import { tdApi } from '@/api/td'
import { useAuthStore } from '@/stores/auth'
import { useTdAccountsStore, tdAccountsPending } from '@/stores/tdAccounts'
import { useTdRiskStatsStore } from '@/stores/tdRiskStats'
import type { TdComplianceThresholds, TdRiskStatsCounters } from '@/types/api'

vi.mock('@/api/td', () => ({
  tdApi: { updateAccount: vi.fn() },
}))

function counters(overrides: Partial<TdRiskStatsCounters> = {}): TdRiskStatsCounters {
  return {
    order_count: 12,
    cancel_count: 2,
    duplicate_open_count: 1,
    duplicate_close_count: 1,
    duplicate_cancel_count: 0,
    ...overrides,
  }
}

const THRESHOLDS: Required<TdComplianceThresholds> = {
  order_count: 10,
  order_cancel_count: 20,
  duplicate_count: 5,
}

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

/** 账户注册表 + 配置镜像（阈值与风控开关来自这里，页面草稿/生效值都以镜像为准） */
function seedAccount(thresholds: Required<TdComplianceThresholds> = THRESHOLDS): void {
  const accounts = useTdAccountsStore()
  accounts.registry = [
    { account_id: 'acc_a', account_name: '账户 A', gateway: 'dztd_ctp', enabled: true },
  ]
  accounts.configs = {
    dztd_ctp: {
      qry_min_interval_ms: 1100,
      ext: {},
      accounts: [{
        account_id: 'acc_a',
        account_name: '账户 A',
        enabled: true,
        risk_control_enabled: true,
        compliance_thresholds: thresholds,
        ext: { broker_id: '9999', password: '****' },
      }],
    },
  }
}

function seedRiskStats(overrides: Partial<TdRiskStatsCounters> = {}): void {
  const store = useTdRiskStatsStore()
  const values = counters(overrides)
  store.available = true
  store.tradingDay = '20261204'
  store.onlineAccounts = ['acc_a']
  store.accounts = [{ account_id: 'acc_a', ...values }]
  store.totals = values
}

function mountPanel() {
  return mount(RiskThresholdPanel)
}

describe('RiskThresholdPanel · 阈值设置（S6 设置截图对象）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    tdAccountsPending.__resetForTests()
    vi.resetAllMocks()
    vi.mocked(tdApi.updateAccount).mockResolvedValue({ ok: true })
    loginAsAdmin()
    seedAccount()
    seedRiskStats()
  })

  it('三个阈值输入框与生效值来自配置镜像', () => {
    const wrapper = mountPanel()

    expect(wrapper.find('[data-test="risk-threshold-input-order"]')
      .element as HTMLInputElement).toBeTruthy()
    const order = wrapper.find('[data-test="risk-threshold-input-order"]')
      .element as HTMLInputElement
    expect(order.value).toBe('10')
    expect((wrapper.find('[data-test="risk-threshold-input-order_cancel"]')
      .element as HTMLInputElement).value).toBe('20')
    expect((wrapper.find('[data-test="risk-threshold-input-duplicate"]')
      .element as HTMLInputElement).value).toBe('5')

    expect(wrapper.find('[data-test="risk-threshold-applied-order"]').text()).toBe('10')
    expect(wrapper.find('[data-test="risk-threshold-applied-order_cancel"]').text()).toBe('20')
    expect(wrapper.find('[data-test="risk-threshold-applied-duplicate"]').text()).toBe('5')
  })

  it('保存把三个阈值作为一个 compliance_thresholds 补丁写回（字段级 merge 的完整三元组）', async () => {
    const wrapper = mountPanel()

    await wrapper.find('[data-test="risk-threshold-input-order"]').setValue('30')
    await wrapper.find('[data-test="risk-threshold-input-duplicate"]').setValue('7')
    await wrapper.find('[data-test="risk-threshold-save"]').trigger('click')
    await flushPromises()

    expect(tdApi.updateAccount).toHaveBeenCalledWith('acc_a', {
      compliance_thresholds: {
        order_count: 30,
        order_cancel_count: 20,
        duplicate_count: 7,
      },
    })
  })

  it('负值 / 小数在提交前被拦住：给出可读原因且保存按钮禁用（不静默归 0）', async () => {
    const wrapper = mountPanel()

    const input = wrapper.find('[data-test="risk-threshold-input-order"]')
    await input.setValue('-1')

    expect(wrapper.find('[data-test="risk-threshold-save"]').attributes('disabled')).toBeDefined()
    expect(wrapper.text()).toContain('阈值必须是非负整数')
    await wrapper.find('[data-test="risk-threshold-save"]').trigger('click')
    await flushPromises()
    expect(tdApi.updateAccount).not.toHaveBeenCalled()
  })

  it('未修改时保存按钮禁用（避免无意义的配置写）', () => {
    const wrapper = mountPanel()
    expect(wrapper.find('[data-test="risk-threshold-save"]').attributes('disabled')).toBeDefined()
  })

  it('风控总开关切换写 risk_control_enabled（不动阈值）', async () => {
    const wrapper = mountPanel()

    await wrapper.find('[data-test="risk-risk-control-switch"] input').setValue(false)
    await flushPromises()

    expect(tdApi.updateAccount).toHaveBeenCalledWith('acc_a', { risk_control_enabled: false })
  })

  it('非 admin：输入与保存禁用（写权限边界在界面层收敛）', () => {
    loginAsUser()
    const wrapper = mountPanel()

    const input = wrapper.find('[data-test="risk-threshold-input-order"]')
      .element as HTMLInputElement
    expect(input.disabled).toBe(true)
    expect(wrapper.find('[data-test="risk-threshold-save"]').attributes('disabled')).toBeDefined()
  })
})

describe('RiskThresholdPanel · 越限预警（S6 警示截图对象）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    tdAccountsPending.__resetForTests()
    vi.resetAllMocks()
    loginAsAdmin()
    seedAccount()
    seedRiskStats()
  })

  it('当前值来自合规统计，达到或超过阈值即标「已达阈值」（判据 >=，不是 ==）', () => {
    // 报单 12 >= 10 → 已达；报撤单 12+2=14 < 20 → 未达；重复 1+1+0=2 < 5 → 未达
    const wrapper = mountPanel()

    expect(wrapper.find('[data-test="risk-current-order"]').text()).toBe('12')
    expect(wrapper.find('[data-test="risk-current-order_cancel"]').text()).toBe('14')
    expect(wrapper.find('[data-test="risk-current-duplicate"]').text()).toBe('2')

    expect(wrapper.find('[data-test="risk-reached-order"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="risk-reached-order_cancel"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="risk-reached-duplicate"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="risk-threshold-value-order"]').text()).toBe('10')
  })

  it('阈值 0 = 不检查：显示未设置，即使当前值很大也不标已达阈值', () => {
    seedAccount({ order_count: 0, order_cancel_count: 0, duplicate_count: 0 })
    const wrapper = mountPanel()

    expect(wrapper.find('[data-test="risk-threshold-value-order"]').text()).toContain('未设置')
    expect(wrapper.find('[data-test="risk-reached-order"]').exists()).toBe(false)
  })

  it('穿越触发与「同一次越限只弹一次」的说明在 UI 上可见（验收方会反复触发）', () => {
    const wrapper = mountPanel()
    const explain = wrapper.find('[data-test="risk-alert-explain"]').text()
    expect(explain).toContain('同一次越限只弹一次')
    expect(explain).toContain('常驻预警')
    expect(explain).toContain('不拒单')
  })

  it('配置区与预警区是两张独立卡片，且告警卡自带账户标识（单张截图能证明是哪户数据）', () => {
    const wrapper = mountPanel()
    const config = wrapper.find('[data-test="risk-threshold-config"]')
    const alert = wrapper.find('[data-test="risk-alert-panel"]')
    expect(config.exists()).toBe(true)
    expect(alert.exists()).toBe(true)
    // 两个卡片区域互不包含：分别截图时不会把对方截进去
    expect(config.element.contains(alert.element)).toBe(false)
    expect(alert.element.contains(config.element)).toBe(false)
    expect(wrapper.find('[data-test="risk-alert-account"]').text()).toContain('账户 A')
  })

  it('配置帧晚于页面到达时草稿回填为生效值（不被误判成「用户已编辑」而卡在 0）', async () => {
    // 直刷 /risk：注册表先到（账户列表可渲染）、td_rtn_config 后到。若回填判据用
    // 「草稿 != 生效值」，配置到达瞬间会被误判成用户编辑 → 输入框停在 0，一保存把已配阈值写回 0。
    const accounts = useTdAccountsStore()
    accounts.registry = [
      { account_id: 'acc_a', account_name: '账户 A', gateway: 'dztd_ctp', enabled: true },
    ]
    accounts.configs = {}

    const wrapper = mountPanel()
    const input = () => wrapper.find('[data-test="risk-threshold-input-order"]')
      .element as HTMLInputElement
    expect(input().value).toBe('0')

    accounts.applyTdConfig('dztd_ctp', {
      qry_min_interval_ms: 1100,
      ext: {},
      accounts: [{
        account_id: 'acc_a',
        account_name: '账户 A',
        enabled: true,
        risk_control_enabled: true,
        compliance_thresholds: { order_count: 10, order_cancel_count: 20, duplicate_count: 5 },
        ext: { broker_id: '9999', password: '****' },
      }],
    })
    await flushPromises()

    expect(input().value).toBe('10')
    // 回填后不应误报「有未保存的修改」
    expect(wrapper.text()).not.toContain('有未保存的修改')
    expect(wrapper.find('[data-test="risk-threshold-save"]').attributes('disabled')).toBeDefined()
  })

  it('账户没有上报计数时当前值显示占位，不显示 0', () => {
    const riskStore = useTdRiskStatsStore()
    riskStore.accounts = []
    riskStore.totals = counters({
      order_count: 0, cancel_count: 0, duplicate_open_count: 0,
      duplicate_close_count: 0, duplicate_cancel_count: 0,
    })
    const wrapper = mountPanel()

    expect(wrapper.find('[data-test="risk-current-order"]').text()).toBe('—')
  })
})
