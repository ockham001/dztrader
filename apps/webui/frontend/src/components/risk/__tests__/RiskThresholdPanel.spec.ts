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
    localStorage.clear()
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
    expect(wrapper.find('[data-test="risk-risk-control-switch"]').attributes('title')).toBe('')

    await wrapper.find('[data-test="risk-risk-control-switch"] input').setValue(false)
    await flushPromises()

    expect(tdApi.updateAccount).toHaveBeenCalledWith('acc_a', { risk_control_enabled: false })
  })

  it('非 admin：输入、保存与风控开关禁用并给出可见原因（写权限边界在界面层收敛）', () => {
    loginAsUser()
    const wrapper = mountPanel()

    const input = wrapper.find('[data-test="risk-threshold-input-order"]')
      .element as HTMLInputElement
    expect(input.disabled).toBe(true)
    expect(wrapper.find('[data-test="risk-threshold-save"]').attributes('disabled')).toBeDefined()
    expect(wrapper.find('[data-test="risk-risk-control-switch"]').attributes('title')).toBe('仅管理员可修改风控开关')
    expect((wrapper.find('[data-test="risk-risk-control-switch"] input').element as HTMLInputElement).disabled).toBe(true)
  })
})

describe('RiskThresholdPanel · 越限预警（S6 警示截图对象）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    localStorage.clear()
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

// #1179：阈值设置 / 越限预警两张表接入共享列宽引擎（S2 接缝：DOM / inline style / aria / title /
// localStorage）。本 spec 以 admin（user.id = 1）登录 → 本地键带 `:1` 用户后缀；
// 两张表 pageId 分别是 risk:threshold-inputs / risk:threshold-alerts，互不串台。
describe('RiskThresholdPanel · 列宽接入共享列宽引擎（#1179）', () => {
  const STATE_KEY = 'dztrader:table-column-state:v1:1'
  const INPUT_PAGE = 'risk:threshold-inputs'
  const ALERT_PAGE = 'risk:threshold-alerts'

  function headWidths(wrapper: ReturnType<typeof mountPanel>, tableTestId: string): string[] {
    return wrapper.find(`[data-test="${tableTestId}"]`)
      .findAll('thead th')
      .map(th => (th.element as HTMLElement).style.width)
  }

  function rowWidths(wrapper: ReturnType<typeof mountPanel>, rowTestId: string): string[] {
    return wrapper.find(`[data-test="${rowTestId}"]`)
      .findAll('td')
      .map(td => (td.element as HTMLElement).style.width)
  }

  function storedPage(page: string): { widths?: Record<string, number> } | undefined {
    const raw = localStorage.getItem(STATE_KEY)
    if (raw === null) return undefined
    const map = JSON.parse(raw) as Record<string, { widths?: Record<string, number> }>
    return map[page]
  }

  function storedWidths(page: string): Record<string, number> | undefined {
    return storedPage(page)?.widths
  }

  beforeEach(() => {
    setActivePinia(createPinia())
    localStorage.clear()
    tdAccountsPending.__resetForTests()
    vi.resetAllMocks()
    vi.mocked(tdApi.updateAccount).mockResolvedValue({ ok: true })
    loginAsAdmin()
    seedAccount()
    seedRiskStats()
  })

  it('默认自适应宽度：阈值设置 [98, 200, 64]、越限预警 [98, 64, 64, 100]；表头与数据格同源', () => {
    const wrapper = mountPanel()
    // 阈值设置：指标列 max(表头 26, 最长指标「重复报单笔数」78) + 20 = 98；阈值列显式 minWidth 180 → 200；
    // 生效值列 表头「生效值」39 + 20 = 59 → 夹下限 64
    expect(headWidths(wrapper, 'risk-threshold-inputs')).toEqual(['98px', '200px', '64px'])
    expect(rowWidths(wrapper, 'risk-threshold-row-order')).toEqual(['98px', '200px', '64px'])
    // 越限预警：指标 98；当前值 表头 39 + 20 → 64；阈值 表头 26 + 20 → 64；状态列显式 minWidth 80 → 100
    expect(headWidths(wrapper, 'risk-alert-table')).toEqual(['98px', '64px', '64px', '100px'])
    expect(rowWidths(wrapper, 'risk-alert-row-order')).toEqual(['98px', '64px', '64px', '100px'])
    // 共享手柄 aria-valuenow 与列宽同源
    expect(wrapper.find('[data-test="risk-threshold-input-resize-threshold"]').attributes('aria-valuenow')).toBe('200')
    expect(wrapper.find('[data-test="risk-alert-resize-current"]').attributes('aria-valuenow')).toBe('64')
    // 每列一个手柄；既有 class 保留
    expect(wrapper.findAll('[data-test="risk-threshold-inputs"] thead th [role="separator"]')).toHaveLength(3)
    expect(wrapper.findAll('[data-test="risk-alert-table"] thead th [role="separator"]')).toHaveLength(4)
    expect(wrapper.findAll('[data-test="risk-alert-table"] thead th.risk-threshold__col-num')).toHaveLength(2)
  })

  it('控件列（阈值输入 minWidth 180 → 200）不包 TableTextCell、不被压扁；文本列用文本容器', () => {
    const wrapper = mountPanel()
    const tds = wrapper.find('[data-test="risk-threshold-row-order"]').findAll('td')
    expect(tds[0].find('.ds-table__cell-text').exists()).toBe(true)
    // 阈值列是输入控件：保持原样、不夹文本容器
    expect(tds[1].find('.ds-table__cell-text').exists()).toBe(false)
    expect(tds[1].find('[data-test="risk-threshold-input-order"]').exists()).toBe(true)
    expect(Number.parseFloat((tds[1].element as HTMLElement).style.width)).toBeGreaterThanOrEqual(200)
    expect(tds[2].find('.ds-table__cell-text').exists()).toBe(true)
    // 预警表：状态格（ds-tag / note）包进文本容器，data-test 与文案保留
    const alertStateTd = wrapper.find('[data-test="risk-alert-row-order"]').findAll('td')[3]
    expect(alertStateTd.find('.ds-table__cell-text').exists()).toBe(true)
    expect(alertStateTd.find('[data-test="risk-reached-order"]').exists()).toBe(true)
  })

  it('截断才挂 title 全文（窄覆盖下）；未截断格不给 title；双击回自适应后 title 消失', async () => {
    // 本面板两张表的可测文本只有固定短文案（指标名 / 未设置（不检查）/ 已达阈值 / 数值列），
    // 生产数据不会自然超过 640px 上限；640 封顶与 title 判据由共享引擎 S3 用例覆盖，这里用
    // 用户收窄覆盖到下限 64 验证「截断才给 title、未截断不给 title」在两张表都生效。
    const wrapper = mountPanel()
    const metricHandle = wrapper.find('[data-test="risk-threshold-input-resize-metric"]')
    const stateHandle = wrapper.find('[data-test="risk-alert-resize-state"]')

    // 默认宽度（指标 98 / 状态 100）下短文本不截断：不挂 title
    expect(wrapper.find('[data-test="risk-threshold-row-order"]').findAll('td')[0].attributes('title'))
      .toBeUndefined()
    expect(wrapper.find('[data-test="risk-alert-row-order"]').findAll('td')[3].attributes('title'))
      .toBeUndefined()
    expect((wrapper.find('[data-test="risk-threshold-applied-order"]')
      .find('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe('44px')

    // 指标列 98 → 64（夹下限）：可用内容宽 44 <「报单笔数」52 → 截断并挂 title 全文
    for (let i = 0; i < 8; i += 1) await metricHandle.trigger('keydown', { key: 'ArrowLeft' })
    expect(headWidths(wrapper, 'risk-threshold-inputs')[0]).toBe('64px')
    expect(wrapper.find('[data-test="risk-threshold-row-order"]').findAll('td')[0].attributes('title'))
      .toBe('报单笔数')
    // 未收窄的短生效值列（64）不截断：不挂 title
    expect(wrapper.find('[data-test="risk-threshold-applied-order"]').attributes('title')).toBeUndefined()

    // 越限预警状态列 100 → 64：可用 44 <「已达阈值」52 → 截断并挂 title 全文
    for (let i = 0; i < 8; i += 1) await stateHandle.trigger('keydown', { key: 'ArrowLeft' })
    expect(headWidths(wrapper, 'risk-alert-table')[3]).toBe('64px')
    expect(wrapper.find('[data-test="risk-alert-row-order"]').findAll('td')[3].attributes('title'))
      .toBe('已达阈值')
    // 未收窄的阈值列（64）不截断：不挂 title
    expect(wrapper.find('[data-test="risk-threshold-value-order"]').attributes('title')).toBeUndefined()

    // 双击状态列手柄回自适应（100）→ 不再截断，title 消失
    await stateHandle.trigger('dblclick')
    expect(headWidths(wrapper, 'risk-alert-table')[3]).toBe('100px')
    expect(wrapper.find('[data-test="risk-alert-row-order"]').findAll('td')[3].attributes('title'))
      .toBeUndefined()
  })

  it('键盘改宽落盘各自页条；两张表 pageId 互不串台；夹 64–1200；重挂载仍生效', async () => {
    const wrapper = mountPanel()
    const inputHandle = wrapper.find('[data-test="risk-threshold-input-resize-metric"]')
    const alertHandle = wrapper.find('[data-test="risk-alert-resize-state"]')

    // 阈值设置表：98 → 114
    await inputHandle.trigger('keydown', { key: 'ArrowRight' })
    expect(inputHandle.attributes('aria-valuenow')).toBe('114')
    expect(headWidths(wrapper, 'risk-threshold-inputs')[0]).toBe('114px')
    expect(rowWidths(wrapper, 'risk-threshold-row-order')[0]).toBe('114px')
    expect(storedWidths(INPUT_PAGE)).toEqual({ metric: 114 })
    // 另一张表未受影响、也还没写自己的页条
    expect(headWidths(wrapper, 'risk-alert-table')[0]).toBe('98px')
    expect(storedPage(ALERT_PAGE)).toBeUndefined()

    // 越限预警表：状态列 100 → 116，写自己的页条
    await alertHandle.trigger('keydown', { key: 'ArrowRight' })
    expect(alertHandle.attributes('aria-valuenow')).toBe('116')
    expect(headWidths(wrapper, 'risk-alert-table')[3]).toBe('116px')
    expect(rowWidths(wrapper, 'risk-alert-row-order')[3]).toBe('116px')
    expect(storedWidths(ALERT_PAGE)).toEqual({ state: 116 })
    expect(storedWidths(INPUT_PAGE)).toEqual({ metric: 114 })

    // ArrowLeft 收窄再 ArrowRight 加回（覆盖值 114 与自适应 98 不同，便于验证重挂载）
    await inputHandle.trigger('keydown', { key: 'ArrowLeft' })
    expect(inputHandle.attributes('aria-valuenow')).toBe('98')
    expect(storedWidths(INPUT_PAGE)).toEqual({ metric: 98 })
    await inputHandle.trigger('keydown', { key: 'ArrowRight' })
    expect(inputHandle.attributes('aria-valuenow')).toBe('114')
    expect(storedWidths(INPUT_PAGE)).toEqual({ metric: 114 })

    // 连续触发夹 64–1200（越限预警状态列）
    for (let i = 0; i < 10; i += 1) await alertHandle.trigger('keydown', { key: 'ArrowLeft' })
    expect(alertHandle.attributes('aria-valuenow')).toBe('64')
    expect(storedWidths(ALERT_PAGE)).toEqual({ state: 64 })
    for (let i = 0; i < 80; i += 1) await alertHandle.trigger('keydown', { key: 'ArrowRight' })
    expect(alertHandle.attributes('aria-valuenow')).toBe('1200')
    expect(storedWidths(ALERT_PAGE)).toEqual({ state: 1200 })

    // 重挂载后两张表的覆盖都仍生效
    wrapper.unmount()
    const w2 = mountPanel()
    expect(headWidths(w2, 'risk-threshold-inputs')[0]).toBe('114px')
    expect(rowWidths(w2, 'risk-threshold-row-order')[0]).toBe('114px')
    expect(headWidths(w2, 'risk-alert-table')[3]).toBe('1200px')
    expect(rowWidths(w2, 'risk-alert-row-order')[3]).toBe('1200px')
  })

  it('双击手柄重置：只清当前表当前列，另一张表的页条覆盖保持不动', async () => {
    const wrapper = mountPanel()
    const inputHandle = wrapper.find('[data-test="risk-threshold-input-resize-applied"]')
    const alertHandle = wrapper.find('[data-test="risk-alert-resize-current"]')
    await inputHandle.trigger('keydown', { key: 'ArrowRight' }) // 64 → 80
    await alertHandle.trigger('keydown', { key: 'ArrowRight' }) // 64 → 80
    expect(storedWidths(INPUT_PAGE)).toEqual({ applied: 80 })
    expect(storedWidths(ALERT_PAGE)).toEqual({ current: 80 })

    await inputHandle.trigger('dblclick')
    expect(headWidths(wrapper, 'risk-threshold-inputs')[2]).toBe('64px')
    expect(rowWidths(wrapper, 'risk-threshold-row-order')[2]).toBe('64px')
    expect(inputHandle.attributes('aria-valuenow')).toBe('64')
    expect(storedWidths(INPUT_PAGE)).toEqual({})
    // 另一张表不受影响
    expect(storedWidths(ALERT_PAGE)).toEqual({ current: 80 })
    expect(headWidths(wrapper, 'risk-alert-table')[1]).toBe('80px')
  })
})
