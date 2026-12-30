import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import TdTransferSerialTab from '../TdTransferSerialTab.vue'
import { useAuthStore } from '@/stores/auth'
import { tdApi } from '@/api/td'
import { ApiError } from '@/api/client'
import { subscribeTdTransfer } from '@/composables/tdTransfer'
import { subscribeTdPasswordUpdate } from '@/composables/tdPasswordUpdate'
import { registerHandler } from '@/composables/wsClient'
import type { TdTransferSerialRow, TdTransfersResponse } from '@/types/api'

// 当日转账流水 tab（#933；契约 rest §2.9.20 / 设计 §4）。
// 覆盖：挂载即加载（只传 accounts、不传 date）、加载/空/失败重试/降级/手动刷新、
// 请求代次（迟到响应丢弃）、列渲染（-1 时间/未知枚举/缺失 ext 统一 —）、无 WS 订阅。

vi.mock('@/api/td', () => ({
  tdApi: { getTransfers: vi.fn() },
}))
// 「不注册任何 WS 订阅」：mock 掉现有订阅入口（若组件将来调用即被捕获）
vi.mock('@/composables/tdTransfer', () => ({
  subscribeTdTransfer: vi.fn(),
}))
vi.mock('@/composables/tdPasswordUpdate', () => ({
  subscribeTdPasswordUpdate: vi.fn(),
}))
vi.mock('@/composables/wsClient', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/composables/wsClient')>()
  return { ...actual, registerHandler: vi.fn() }
})

let wrapper: VueWrapper | null = null

function serialRow(overrides: Partial<TdTransferSerialRow> = {}): TdTransferSerialRow {
  return {
    account_id: 'account_001',
    date: '20261217',
    time: 34200,
    direction: 'in',
    amount: 1234567.89,
    status: 'valid',
    ext: {
      trade_code: '202001',
      bank_account: '6222020200112233',
      plate_serial: 1001,
      bank_serial: 'B-1001',
      future_serial: 2002,
      error_msg: '银行返回错误',
    },
    ...overrides,
  }
}

function available(items: TdTransferSerialRow[], overrides: Partial<TdTransfersResponse> = {}): TdTransfersResponse {
  return {
    available: true,
    trading_day: '20261217',
    online_accounts: ['account_001'],
    items,
    next_cursor: null,
    ...overrides,
  } as TdTransfersResponse
}

function mountTab(props: { accountId?: string; accountName?: string } = {}): VueWrapper {
  wrapper = mount(TdTransferSerialTab, {
    props: {
      accountId: 'account_001',
      accountName: '主账户',
      ...props,
    },
  })
  return wrapper
}

function deferred<T>() {
  let resolve!: (value: T) => void
  let reject!: (reason?: unknown) => void
  const promise = new Promise<T>((res, rej) => {
    resolve = res
    reject = rej
  })
  return { promise, resolve, reject }
}

beforeEach(() => {
  vi.resetAllMocks()
  // #1179：列宽持久化适配器缺省读 auth store（按用户命名空间），组件原先不依赖 pinia，
  // 挂载前需要激活 Pinia；存量用例未登录 → 读写无后缀键。
  setActivePinia(createPinia())
  localStorage.clear()
})

afterEach(() => {
  wrapper?.unmount()
  wrapper = null
  vi.useRealTimers()
  document.body.innerHTML = ''
  localStorage.clear()
})

describe('TdTransferSerialTab · 加载与请求口径', () => {
  it('挂载即加载：只传 accounts:[accountId]、不传 date；加载中 role=status；成功后渲染行', async () => {
    const pending = deferred<TdTransfersResponse>()
    vi.mocked(tdApi.getTransfers).mockImplementation(() => pending.promise)

    const w = mountTab()

    const loading = w.find('[data-test="td-transfer-serials-loading"]')
    expect(loading.exists()).toBe(true)
    expect(loading.attributes('role')).toBe('status')
    expect(w.find('[data-test="td-transfer-serials"]').attributes('aria-busy')).toBe('true')
    expect(tdApi.getTransfers).toHaveBeenCalledTimes(1)
    const query = vi.mocked(tdApi.getTransfers).mock.calls[0][0] as Record<string, unknown>
    expect(query).toEqual({ accounts: ['account_001'] })
    expect(query).not.toHaveProperty('date')

    pending.resolve(available([serialRow()]))
    await flushPromises()

    expect(w.find('[data-test="td-transfer-serials-loading"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-serials"]').attributes('aria-busy')).toBeUndefined()
    expect(w.findAll('[data-test="td-transfer-serial-row"]')).toHaveLength(1)
    expect(w.find('[data-test="td-transfer-serials-trading-day"]').text()).toContain('2026-12-17')
    expect(w.find('[data-test="td-transfer-serials-account"]').text()).toContain('主账户')
  })

  it('账户名缺省时回落到 accountId', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValue(available([]))
    const w = mountTab({ accountName: '' })
    await flushPromises()
    expect(w.find('[data-test="td-transfer-serials-account"]').text()).toContain('account_001')
  })
})

describe('TdTransferSerialTab · 行渲染（-1 时间 / 未知枚举 / 缺失字段统一 —）', () => {
  it('表头与 9 列取值：时间/方向/金额/状态/银行账号/三类流水号/错误信息', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValue(available([serialRow()]))
    const w = mountTab()
    await flushPromises()

    expect(w.findAll('thead th').map(th => th.text())).toEqual([
      '时间', '方向', '金额', '状态', '银行账号', '平台流水号', '银行流水号', '期货流水号', '错误信息',
    ])
    const cells = w.find('[data-test="td-transfer-serial-row"]')
    expect(cells.find('[data-test="td-transfer-serial-time"]').text()).toBe('09:30:00')
    expect(cells.find('[data-test="td-transfer-serial-direction"]').text()).toBe('入金')
    expect(cells.find('[data-test="td-transfer-serial-amount"]').text()).toBe('1,234,567.89')
    expect(cells.find('[data-test="td-transfer-serial-status"]').text()).toBe('有效')
    expect(cells.find('[data-test="td-transfer-serial-bank-account"]').text()).toBe('6222020200112233')
    expect(cells.find('[data-test="td-transfer-serial-plate-serial"]').text()).toBe('1001')
    expect(cells.find('[data-test="td-transfer-serial-bank-serial"]').text()).toBe('B-1001')
    expect(cells.find('[data-test="td-transfer-serial-future-serial"]').text()).toBe('2002')
    expect(cells.find('[data-test="td-transfer-serial-error-msg"]').text()).toBe('银行返回错误')
  })

  it('time=-1、未知方向/状态、缺失 ext 键与空 error_msg 都显示 —（不是 0 或空）', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValue(available([
      serialRow({
        time: -1,
        direction: 'unknown',
        amount: 0,
        status: 'unknown',
        ext: { trade_code: '202001', bank_account: '   ', error_msg: '' },
      }),
      serialRow({
        direction: 'future_direction',
        status: 'future_status',
        ext: { future_serial: 0 },
      }),
    ]))
    const w = mountTab()
    await flushPromises()

    const rows = w.findAll('[data-test="td-transfer-serial-row"]')
    expect(rows).toHaveLength(2)
    const first = rows[0]
    expect(first.find('[data-test="td-transfer-serial-time"]').text()).toBe('—')
    expect(first.find('[data-test="td-transfer-serial-direction"]').text()).toBe('未知')
    expect(first.find('[data-test="td-transfer-serial-amount"]').text()).toBe('0.00')
    expect(first.find('[data-test="td-transfer-serial-status"]').text()).toBe('未知')
    expect(first.find('[data-test="td-transfer-serial-bank-account"]').text()).toBe('—')
    expect(first.find('[data-test="td-transfer-serial-plate-serial"]').text()).toBe('—')
    expect(first.find('[data-test="td-transfer-serial-bank-serial"]').text()).toBe('—')
    expect(first.find('[data-test="td-transfer-serial-future-serial"]').text()).toBe('—')
    expect(first.find('[data-test="td-transfer-serial-error-msg"]').text()).toBe('—')

    const second = rows[1]
    expect(second.find('[data-test="td-transfer-serial-direction"]').text()).toBe('未知')
    expect(second.find('[data-test="td-transfer-serial-status"]').text()).toBe('未知')
    // 流水号 0 是合法数字，不显示占位
    expect(second.find('[data-test="td-transfer-serial-future-serial"]').text()).toBe('0')
    expect(second.find('[data-test="td-transfer-serial-error-msg"]').text()).toBe('—')
  })
})

describe('TdTransferSerialTab · 空态 / 失败态 / 降级态（互斥，不互相冒充）', () => {
  it('空态：items=[] 是「无流水」而不是失败/降级', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValue(available([]))
    const w = mountTab()
    await flushPromises()

    const empty = w.find('[data-test="td-transfer-serials-empty"]')
    expect(empty.exists()).toBe(true)
    expect(empty.text()).toContain('当日暂无转账流水')
    expect(w.find('[data-test="td-transfer-serials-error"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-serials-degraded"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-serial-row"]').exists()).toBe(false)
    expect(w.find('table').exists()).toBe(false)
  })

  it('失败态：展示服务端返回的错误文案；不自动重试；点击「重试」成功恢复表格', async () => {
    vi.useFakeTimers()
    vi.mocked(tdApi.getTransfers).mockRejectedValueOnce(new ApiError(500, { error: '交易库查询失败' }))
    const w = mountTab()
    await flushPromises()

    const error = w.find('[data-test="td-transfer-serials-error"]')
    expect(error.exists()).toBe(true)
    expect(error.attributes('role')).toBe('alert')
    expect(error.text()).toContain('交易库查询失败')
    expect(w.find('[data-test="td-transfer-serials-retry"]').exists()).toBe(true)
    expect(w.find('[data-test="td-transfer-serials-empty"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-serial-row"]').exists()).toBe(false)

    // 失败后不自动重试（不轮询）
    await vi.advanceTimersByTimeAsync(60_000)
    expect(tdApi.getTransfers).toHaveBeenCalledTimes(1)

    vi.mocked(tdApi.getTransfers).mockResolvedValue(available([serialRow()]))
    await w.find('[data-test="td-transfer-serials-retry"]').trigger('click')
    await flushPromises()

    expect(tdApi.getTransfers).toHaveBeenCalledTimes(2)
    expect(w.find('[data-test="td-transfer-serials-error"]').exists()).toBe(false)
    expect(w.findAll('[data-test="td-transfer-serial-row"]')).toHaveLength(1)
  })

  it('失败兜底：网络/未知异常给通用中文错误，不回显底层英文信息', async () => {
    vi.mocked(tdApi.getTransfers).mockRejectedValueOnce(new Error('socket hang up'))
    const w = mountTab()
    await flushPromises()

    const error = w.find('[data-test="td-transfer-serials-error"]')
    expect(error.text()).toContain('查询当日流水失败，请稍后重试')
    expect(error.text()).not.toContain('socket hang up')
  })

  it('降级态：available:false 展示现有原因码文案，不显示行/空态/错误，不自动重试；刷新可恢复', async () => {
    vi.useFakeTimers()
    vi.mocked(tdApi.getTransfers).mockResolvedValueOnce({ available: false, reason: 'busy' })
    const w = mountTab()
    await flushPromises()

    const degraded = w.find('[data-test="td-transfer-serials-degraded"]')
    expect(degraded.exists()).toBe(true)
    expect(degraded.attributes('role')).toBe('status')
    expect(degraded.text()).toContain('交易数据暂不可用（交易库繁忙）')
    expect(w.find('[data-test="td-transfer-serials-empty"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-serials-error"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-serial-row"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-serials-trading-day"]').text()).toContain('—')

    await vi.advanceTimersByTimeAsync(60_000)
    expect(tdApi.getTransfers).toHaveBeenCalledTimes(1)

    vi.mocked(tdApi.getTransfers).mockResolvedValue(available([serialRow()]))
    await w.find('[data-test="td-transfer-serials-refresh"]').trigger('click')
    await flushPromises()

    expect(tdApi.getTransfers).toHaveBeenCalledTimes(2)
    expect(w.find('[data-test="td-transfer-serials-degraded"]').exists()).toBe(false)
    expect(w.findAll('[data-test="td-transfer-serial-row"]')).toHaveLength(1)
  })
})

describe('TdTransferSerialTab · 手动刷新与请求代次', () => {
  it('手动刷新再次请求并更新行；加载中禁用刷新按钮', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValueOnce(available([serialRow()]))
    const w = mountTab()
    await flushPromises()
    expect(w.find('[data-test="td-transfer-serial-time"]').text()).toBe('09:30:00')

    const pending = deferred<TdTransfersResponse>()
    vi.mocked(tdApi.getTransfers).mockImplementationOnce(() => pending.promise)
    const refresh = w.find('[data-test="td-transfer-serials-refresh"]')
    await refresh.trigger('click')

    expect(tdApi.getTransfers).toHaveBeenCalledTimes(2)
    expect(w.find('[data-test="td-transfer-serials-refresh"]').attributes('disabled')).toBeDefined()
    expect(w.find('[data-test="td-transfer-serials-loading"]').exists()).toBe(true)

    pending.resolve(available([serialRow({ time: 3600, direction: 'out', status: 'reversed' })]))
    await flushPromises()

    expect(w.find('[data-test="td-transfer-serials-refresh"]').attributes('disabled')).toBeUndefined()
    expect(w.findAll('[data-test="td-transfer-serial-row"]')).toHaveLength(1)
    expect(w.find('[data-test="td-transfer-serial-time"]').text()).toBe('01:00:00')
    expect(w.find('[data-test="td-transfer-serial-direction"]').text()).toBe('出金')
    expect(w.find('[data-test="td-transfer-serial-status"]').text()).toBe('已冲正')
  })

  it('请求代次守卫：账户切换时旧账户的迟到响应不覆盖新账户数据', async () => {
    const first = deferred<TdTransfersResponse>()
    const second = deferred<TdTransfersResponse>()
    vi.mocked(tdApi.getTransfers)
      .mockImplementationOnce(() => first.promise)
      .mockImplementationOnce(() => second.promise)

    const w = mountTab({ accountId: 'account_001', accountName: '账户一' })
    await w.setProps({ accountId: 'account_002', accountName: '账户二' })

    expect(tdApi.getTransfers).toHaveBeenCalledTimes(2)
    expect(vi.mocked(tdApi.getTransfers).mock.calls[1][0]).toEqual({ accounts: ['account_002'] })

    second.resolve(available([serialRow({ account_id: 'account_002', time: 3600 })]))
    await flushPromises()
    expect(w.find('[data-test="td-transfer-serial-time"]').text()).toBe('01:00:00')

    // 旧账户（account_001）迟到响应：必须被 requestSeq 丢弃，不能覆盖 account_002
    first.resolve(available([serialRow({ account_id: 'account_001', time: 34200 })]))
    await flushPromises()

    const rows = w.findAll('[data-test="td-transfer-serial-row"]')
    expect(rows).toHaveLength(1)
    expect(w.find('[data-test="td-transfer-serial-time"]').text()).toBe('01:00:00')
    expect(w.find('[data-test="td-transfer-serials-account"]').text()).toContain('账户二')
  })
})

describe('TdTransferSerialTab · 不注册任何 WS 订阅', () => {
  it('成功/失败/降级/刷新全程不调用 WS 订阅或注册入口（纯 REST）', async () => {
    vi.mocked(tdApi.getTransfers)
      .mockResolvedValueOnce(available([serialRow()]))
      .mockResolvedValueOnce({ available: false, reason: 'busy' })
    const w = mountTab()
    await flushPromises()
    await w.find('[data-test="td-transfer-serials-refresh"]').trigger('click')
    await flushPromises()

    expect(tdApi.getTransfers).toHaveBeenCalledTimes(2)
    expect(subscribeTdTransfer).not.toHaveBeenCalled()
    expect(subscribeTdPasswordUpdate).not.toHaveBeenCalled()
    expect(registerHandler).not.toHaveBeenCalled()
  })
})

describe('TdTransferSerialTab · 原生表格列宽（#1179，共享列宽引擎）', () => {
  const STORAGE_KEY = 'dztrader:table-column-state:v1:1'
  const PAGE_ID = 'trading-accounts:transfer-serials'
  const COLUMNS: Array<[string, string, number]> = [
    ['time', '时间', 84],
    ['direction', '方向', 64],
    ['amount', '金额', 116],
    ['status', '状态', 64],
    ['bank_account', '银行账号', 148],
    ['plate_serial', '平台流水号', 85],
    ['bank_serial', '银行流水号', 85],
    ['future_serial', '期货流水号', 85],
    ['error_msg', '错误信息', 98],
  ]

  beforeEach(() => {
    useAuthStore().user = {
      id: 1,
      username: 'tester',
      display_name: 'Tester',
      email: 'tester@example.com',
      role: 'user',
      status: 'online',
      created_at: '2026-08-01',
    }
  })

  function pageWidths(): Record<string, number> {
    const raw = localStorage.getItem(STORAGE_KEY)
    if (raw === null) return {}
    const parsed = JSON.parse(raw) as Record<string, { widths?: Record<string, number> }>
    return parsed[PAGE_ID]?.widths ?? {}
  }

  function headerWidths(w: VueWrapper): string[] {
    return w.findAll('thead th').map(th => (th.element as HTMLElement).style.width)
  }

  it('默认自适应宽度 + 手柄语义与同源宽度（11px 字体配置、20px 水平内边距手算字面量）', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValue(available([serialRow()]))
    const w = mountTab()
    await flushPromises()

    // 估算回落按 ASCII 8px / 非 ASCII 13px；列宽 = clamp(max(表头, 行最宽) + 20, 64, 640)（均无显式 minWidth）
    // time：表头 26 / 行 '09:30:00'=64 → 64+20=84
    // direction / status：表头 26 / 行「入金」「有效」=26 → 26+20=46 → 夹下限 64
    // amount：行 '1,234,567.89'=12×8=96 → 96+20=116
    // bank_account：'6222020200112233'=16×8=128 → 128+20=148
    // plate/bank/future_serial：表头 5×13=65 / 值 ≤ 48 → 65+20=85
    // error_msg：行「银行返回错误」=6×13=78 → 78+20=98
    expect(headerWidths(w)).toEqual(COLUMNS.map(([, , width]) => `${width}px`))
    const row = w.find('[data-test="td-transfer-serial-row"]')
    expect(row.findAll('td').map(td => (td.element as HTMLElement).style.width))
      .toEqual(COLUMNS.map(([, , width]) => `${width}px`))

    for (const [key, label, width] of COLUMNS) {
      const handle = w.find(`[data-test="td-transfer-serial-resize-${key}"]`)
      expect(handle.exists(), `缺少手柄 ${key}`).toBe(true)
      expect(handle.attributes('role')).toBe('separator')
      expect(handle.attributes('aria-label')).toBe(`调整 ${label} 列宽，双击恢复自动列宽`)
      expect(handle.attributes('aria-valuenow')).toBe(String(width))
    }
    w.unmount()
  })

  it('超 640 封顶 + title 全文；未截断格无 title；TableTextCell 内层 max-width = 列宽 - 20', async () => {
    const longError = 'x'.repeat(90)
    const base = serialRow()
    vi.mocked(tdApi.getTransfers).mockResolvedValue(available([
      serialRow({ ext: { ...base.ext, error_msg: longError } }),
    ]))
    const w = mountTab()
    await flushPromises()

    expect(headerWidths(w)[8]).toBe('640px')
    const errorCell = w.find('[data-test="td-transfer-serial-error-msg"]')
    expect((errorCell.element as HTMLElement).style.width).toBe('640px')
    expect(errorCell.attributes('title')).toBe(longError)
    expect((errorCell.find('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe('620px')
    expect(w.find('[data-test="td-transfer-serial-time"]').attributes('title')).toBeUndefined()
    w.unmount()
  })

  it('键盘 ArrowRight / ArrowLeft 覆盖 ±16px、夹 64–1200 并落盘到 transfer-serials 页条；重挂载仍生效', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValue(available([serialRow()]))
    const w = mountTab()
    await flushPromises()
    const handle = () => w.find('[data-test="td-transfer-serial-resize-bank_account"]')
    expect(pageWidths()).toEqual({})

    await handle().trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w)[4]).toBe('164px')
    expect((w.find('[data-test="td-transfer-serial-bank-account"]').element as HTMLElement).style.width)
      .toBe('164px')
    expect(handle().attributes('aria-valuenow')).toBe('164')
    expect(pageWidths()).toEqual({ bank_account: 164 })
    const stored = JSON.parse(localStorage.getItem(STORAGE_KEY) ?? '{}') as Record<string, unknown>
    expect(stored[PAGE_ID]).toMatchObject({
      version: 1,
      order: COLUMNS.map(([key]) => key),
    })

    await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(headerWidths(w)[4]).toBe('148px')
    for (let i = 0; i < 10; i += 1) await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(headerWidths(w)[4]).toBe('64px')
    for (let i = 0; i < 80; i += 1) await handle().trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w)[4]).toBe('1200px')

    await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(pageWidths()).toEqual({ bank_account: 1184 })
    w.unmount()
    vi.mocked(tdApi.getTransfers).mockResolvedValue(available([serialRow()]))
    const w2 = mountTab()
    await flushPromises()
    expect(headerWidths(w2)[4]).toBe('1184px')
    expect(w2.find('[data-test="td-transfer-serial-resize-bank_account"]').attributes('aria-valuenow'))
      .toBe('1184')
    w2.unmount()
  })

  it('双击手柄清除该列覆盖：回到自适应、页条 widths 清空该 key', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValue(available([serialRow()]))
    const w = mountTab()
    await flushPromises()
    await w.find('[data-test="td-transfer-serial-resize-time"]').trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w)[0]).toBe('100px')
    expect(pageWidths()).toEqual({ time: 100 })

    await w.find('[data-test="td-transfer-serial-resize-time"]').trigger('dblclick')
    expect(headerWidths(w)[0]).toBe('84px')
    expect(pageWidths()).toEqual({})
    expect(w.find('[data-test="td-transfer-serial-resize-time"]').attributes('aria-valuenow')).toBe('84')
    w.unmount()
  })
})
