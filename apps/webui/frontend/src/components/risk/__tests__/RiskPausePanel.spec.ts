import { describe, it, expect, beforeEach, vi } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import RiskPausePanel from '../RiskPausePanel.vue'
import { tdApi } from '@/api/td'
import { useAuthStore } from '@/stores/auth'
import { useProcessStore } from '@/stores/process'
import { useTdAccountsStore, tdAccountsPending } from '@/stores/tdAccounts'
import type { TdState } from '@/types/api'

vi.mock('@/api/td', () => ({
  tdApi: {
    updateAccount: vi.fn(),
    loginAccount: vi.fn(),
    logoutAccount: vi.fn(),
  },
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

/** 账户注册表 + 配置镜像 + 细状态（会话状态决定「强制登出」是否可用） */
function seedAccount(options: { paused?: boolean; state?: TdState } = {}): void {
  const { paused = false, state = 'Ready' } = options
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
        enabled: true,
        trading_paused: paused,
        risk_control_enabled: false,
        ext: { broker_id: '9999', password: '****' },
      }],
    },
  }
  accounts.statuses = {
    acc_a: {
      account_id: 'acc_a',
      state,
      date: '20261204',
      login_time: '2026-12-04 08:30:00',
      progress_desc: '',
      progress_min: 0,
      progress_max: 10,
      progress_current: 10,
      last_error: null,
      // #790：settlement_unconfirmed 是 required 字段（契约 td-status §2.1），测试恒为正常
      settlement_unconfirmed: false,
      ext: {},
    },
  }
  // 网关 Running 是登出入口的可用条件之一（进程镜像）
  useProcessStore().statuses = {
    dztd_ctp: { name: 'dztd_ctp', state: 'Running', pid: 100 },
  }
}

function mountPanel() {
  return mount(RiskPausePanel)
}

describe('RiskPausePanel · 暂停交易与强制登出（S9）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    tdAccountsPending.__resetForTests()
    vi.resetAllMocks()
    vi.mocked(tdApi.updateAccount).mockResolvedValue({ ok: true })
    vi.mocked(tdApi.logoutAccount).mockResolvedValue({ ok: true })
    loginAsAdmin()
    seedAccount()
  })

  it('文案讲清「只拦新报单、不拦撤单」与「暂停 ≠ 禁用」（验收方会误判为缺陷）', () => {
    const wrapper = mountPanel()
    const explain = wrapper.find('[data-test="risk-pause-explain"]').text()
    expect(explain).toContain('新报单在本地被拒绝')
    expect(explain).toContain('撤单不受影响')
    expect(explain).toContain('禁用')
    expect(explain).toContain('会话保持在线')
  })

  it('会话状态取自细状态镜像（Ready → 就绪）', () => {
    const wrapper = mountPanel()
    expect(wrapper.find('[data-test="risk-pause-state-acc_a"]').text()).toBe('就绪')
  })

  it('拨动暂停开关调用 setTradingPaused（走 UpdateAccount 的 trading_paused，不碰 enabled）', async () => {
    const wrapper = mountPanel()

    await wrapper.find('[data-test="risk-pause-toggle-acc_a"] input').setValue(true)
    await flushPromises()

    expect(tdApi.updateAccount).toHaveBeenCalledWith('acc_a', { trading_paused: true })
  })

  it('已暂停账户显示「暂停中」与徽章（暂停状态取自配置镜像）', () => {
    seedAccount({ paused: true })
    const wrapper = mountPanel()

    expect(wrapper.find('[data-test="risk-pause-badge"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="risk-pause-row-acc_a"]').text()).toContain('暂停中（新报单被拒）')
  })

  it('强制登出调用 logout 链路（任意非未登录状态可发 = 强制中断）', async () => {
    const wrapper = mountPanel()

    const button = wrapper.find('[data-test="risk-force-logout-acc_a"]')
    expect(button.attributes('disabled')).toBeUndefined()
    await button.trigger('click')
    await flushPromises()

    expect(tdApi.logoutAccount).toHaveBeenCalledWith('acc_a')
  })

  it('未登录账户的强制登出按钮禁用（无事可中断）', () => {
    seedAccount({ state: 'Idle' })
    const wrapper = mountPanel()
    expect(wrapper.find('[data-test="risk-force-logout-acc_a"]').attributes('disabled')).toBeDefined()
  })

  it('非 admin：开关与强制登出均禁用', () => {
    loginAsUser()
    const wrapper = mountPanel()

    expect(wrapper.find('[data-test="risk-pause-toggle-acc_a"] input')
      .attributes('disabled')).toBeDefined()
    expect(wrapper.find('[data-test="risk-force-logout-acc_a"]').attributes('disabled')).toBeDefined()
  })

  it('无交易账户：空态提示而不是空表格', () => {
    const accounts = useTdAccountsStore()
    accounts.registry = []
    accounts.configs = {}
    accounts.statuses = {}
    const wrapper = mountPanel()

    expect(wrapper.find('[data-test="risk-pause-no-account"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="risk-pause-table"]').exists()).toBe(false)
  })
})
