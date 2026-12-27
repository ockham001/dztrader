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
    localStorage.clear()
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

// #1179：暂停交易 / 强制登出表接入共享列宽引擎（S2 接缝：DOM / inline style / aria / title /
// localStorage）。本 spec 以 admin（user.id = 1）登录 → 本地键带 `:1` 用户后缀。
describe('RiskPausePanel · 列宽接入共享列宽引擎（#1179）', () => {
  const STATE_KEY = 'dztrader:table-column-state:v1:1'
  const PAGE = 'risk:pause'
  const LONG_NAME = 'x'.repeat(90)

  function headWidths(wrapper: ReturnType<typeof mountPanel>): string[] {
    return wrapper.findAll('thead th').map(th => (th.element as HTMLElement).style.width)
  }

  function rowWidths(wrapper: ReturnType<typeof mountPanel>): string[] {
    return wrapper.find('[data-test="risk-pause-row-acc_a"]')
      .findAll('td')
      .map(td => (td.element as HTMLElement).style.width)
  }

  function storedWidths(): Record<string, number> | undefined {
    const raw = localStorage.getItem(STATE_KEY)
    if (raw === null) return undefined
    const map = JSON.parse(raw) as Record<string, { widths?: Record<string, number> }>
    return map[PAGE]?.widths
  }

  /** 长账户名种子：配置镜像的 account_name 覆盖注册表（空串会回落 id） */
  function seedLongAccountName(name: string): void {
    seedAccount()
    const accounts = useTdAccountsStore()
    accounts.configs = {
      dztd_ctp: {
        qry_min_interval_ms: 1100,
        ext: {},
        accounts: [{
          account_id: 'acc_a',
          account_name: name,
          enabled: true,
          trading_paused: false,
          risk_control_enabled: false,
          ext: { broker_id: '9999', password: '****' },
        }],
      },
    }
  }

  beforeEach(() => {
    setActivePinia(createPinia())
    localStorage.clear()
    tdAccountsPending.__resetForTests()
    vi.resetAllMocks()
    vi.mocked(tdApi.updateAccount).mockResolvedValue({ ok: true })
    vi.mocked(tdApi.logoutAccount).mockResolvedValue({ ok: true })
    loginAsAdmin()
    seedAccount()
  })

  it('默认自适应宽度：账户 180（minWidth 160 + 20）/ 会话状态 170（text 150 + 20）/ 暂停交易 240（minWidth 220 + 20）/ 强制登出 120（固定）', () => {
    const wrapper = mountPanel()
    expect(headWidths(wrapper)).toEqual(['180px', '170px', '240px', '120px'])
    expect(rowWidths(wrapper)).toEqual(['180px', '170px', '240px', '120px'])
    // 三列可调（aria-valuenow 与列宽同源）、强制登出固定列无手柄
    expect(wrapper.find('[data-test="risk-pause-resize-account"]').attributes('aria-valuenow')).toBe('180')
    expect(wrapper.find('[data-test="risk-pause-resize-state"]').attributes('aria-valuenow')).toBe('170')
    expect(wrapper.find('[data-test="risk-pause-resize-pause"]').attributes('aria-valuenow')).toBe('240')
    expect(wrapper.findAll('thead th [role="separator"]')).toHaveLength(3)
    const ths = wrapper.findAll('thead th')
    expect(ths[3].find('[role="separator"]').exists()).toBe(false)
    expect(ths[3].find('.ds-table__cell-text').exists()).toBe(false)
    expect((ths[3].element as HTMLElement).style.width).toBe('120px')
  })

  it('控件列不包 TableTextCell：暂停开关 / 强制登出按钮原样；账户 / 会话状态格用文本容器', () => {
    const wrapper = mountPanel()
    const row = wrapper.find('[data-test="risk-pause-row-acc_a"]')
    const tds = row.findAll('td')
    expect(tds[0].find('.ds-table__cell-text').exists()).toBe(true)
    expect(tds[1].find('.ds-table__cell-text').exists()).toBe(true)
    // 暂停交易：SyncSwitch + 文案不包文本容器，既有 data-test / title 保留
    expect(tds[2].find('.ds-table__cell-text').exists()).toBe(false)
    expect(tds[2].find('[data-test="risk-pause-toggle-acc_a"]').exists()).toBe(true)
    expect(tds[2].find('.risk-pause__text').text()).toBe('正常（可报单）')
    // 强制登出：按钮原样
    expect(tds[3].find('.ds-table__cell-text').exists()).toBe(false)
    expect(tds[3].find('[data-test="risk-force-logout-acc_a"]').exists()).toBe(true)
    expect(tds[3].find('[data-test="risk-force-logout-acc_a"]').text()).toBe('强制登出')
  })

  it('超 640 封顶 + title：长账户名列 640px、该格 title 全文、内层 max-width 620px；短状态格无 title', () => {
    seedLongAccountName(LONG_NAME)
    const wrapper = mountPanel()
    expect(headWidths(wrapper)).toEqual(['640px', '170px', '240px', '120px'])
    const row = wrapper.find('[data-test="risk-pause-row-acc_a"]')
    const accountTd = row.findAll('td')[0]
    expect(accountTd.attributes('title')).toBe(LONG_NAME)
    expect((accountTd.find('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe('620px')
    // 短状态格不截断 → 不挂 title
    expect(wrapper.find('[data-test="risk-pause-state-acc_a"]').attributes('title')).toBeUndefined()
    // 暂停文案 / 强制登出控件列不挂 title
    expect(row.findAll('td')[2].attributes('title')).toBeUndefined()
    expect(row.findAll('td')[3].attributes('title')).toBeUndefined()
  })

  it('键盘 ArrowRight/ArrowLeft：±16px、aria-valuenow 与 td 同步、落盘当前页条（:1）、夹 64–1200、重挂载仍生效', async () => {
    const wrapper = mountPanel()
    const handle = wrapper.find('[data-test="risk-pause-resize-state"]')

    await handle.trigger('keydown', { key: 'ArrowRight' })
    expect(handle.attributes('aria-valuenow')).toBe('186')
    expect(headWidths(wrapper)[1]).toBe('186px')
    expect(rowWidths(wrapper)[1]).toBe('186px')
    expect(storedWidths()).toEqual({ state: 186 })

    await handle.trigger('keydown', { key: 'ArrowLeft' })
    expect(handle.attributes('aria-valuenow')).toBe('170')
    expect((wrapper.find('[data-test="risk-pause-state-acc_a"]').element as HTMLElement).style.width).toBe('170px')
    expect(storedWidths()).toEqual({ state: 170 })

    // 连续触发夹 64–1200
    for (let i = 0; i < 10; i += 1) await handle.trigger('keydown', { key: 'ArrowLeft' })
    expect(handle.attributes('aria-valuenow')).toBe('64')
    expect(storedWidths()).toEqual({ state: 64 })
    for (let i = 0; i < 80; i += 1) await handle.trigger('keydown', { key: 'ArrowRight' })
    expect(handle.attributes('aria-valuenow')).toBe('1200')
    expect(storedWidths()).toEqual({ state: 1200 })

    // 重挂载后覆盖仍生效
    wrapper.unmount()
    const w2 = mountPanel()
    expect(headWidths(w2)[1]).toBe('1200px')
    expect(rowWidths(w2)[1]).toBe('1200px')
    expect(w2.find('[data-test="risk-pause-resize-state"]').attributes('aria-valuenow')).toBe('1200')
  })

  it('双击手柄重置：宽度回自适应 170px、页条 widths 清空该 key', async () => {
    const wrapper = mountPanel()
    const handle = wrapper.find('[data-test="risk-pause-resize-state"]')
    await handle.trigger('keydown', { key: 'ArrowRight' })
    expect(headWidths(wrapper)[1]).toBe('186px')
    expect(storedWidths()).toEqual({ state: 186 })

    await handle.trigger('dblclick')
    expect(headWidths(wrapper)[1]).toBe('170px')
    expect(rowWidths(wrapper)[1]).toBe('170px')
    expect(handle.attributes('aria-valuenow')).toBe('170')
    expect(storedWidths()).toEqual({})
  })
})
