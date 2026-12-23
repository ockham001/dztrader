import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { DOMWrapper, mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import { createPinia, setActivePinia } from 'pinia'
import TdAccountTransferDialog from '../TdAccountTransferDialog.vue'
import { tdApi } from '@/api/td'
import { ApiError, ApiTimeoutError } from '@/api/client'
import { resetOverlayStackForTest } from '@/composables/overlayStack'
import { useAuthStore } from '@/stores/auth'
import {
  TD_BANK_BALANCE_TIMEOUT_MS,
  notifyTdBankBalanceRsp,
  resetTdBankBalanceForTest,
} from '@/composables/tdBankBalance'
import type { TdBankBalanceRsp } from '@/types/api'

// 出入金弹窗 · 银行余额查询（#934；契约 rest §2.9.21 / 契约 td-account-ops / 契约 webui-ws §5）。
// 覆盖：入金/出金表单入口（当日流水 tab 无）、字段校验、请求 body、查询中禁用与状态、
// 成功展示金额/时间、失败中文原因与错误码兜底、密码过滤、10 秒未确认不重试可重查、
// 早到结果、request_id=0/未知/不匹配/重复、字段变化清空与在途作废、409 busy、无障碍、
// 密码不落盘/不回显。

vi.mock('@/api/td', () => ({
  tdApi: {
    submitTransfer: vi.fn(),
    getTransfers: vi.fn(),
    queryBankBalance: vi.fn(),
  },
}))

let wrapper: VueWrapper | null = null

function loginAs(id: number, role: 'admin' | 'user' = 'admin'): void {
  useAuthStore().user = {
    id,
    username: `user${id}`,
    display_name: `User ${id}`,
    email: `u${id}@x.com`,
    role,
    status: 'online',
    created_at: '2026-08-01',
  }
}

/** Modal 已 Teleport 到 body（#1119）：对话框内元素不在 wrapper 内，统一从 document.body 查 */
const bodyDom = () => new DOMWrapper(document.body)

function mountDialog(overrides: Partial<{
  open: boolean
  accountId: string
  accountName: string
}> = {}) {
  wrapper = mount(TdAccountTransferDialog, {
    props: {
      open: true,
      accountId: 'account_001',
      accountName: '主账户',
      ...overrides,
    },
    attachTo: document.body,
  })
  return wrapper
}

function bankRsp(overrides: Partial<TdBankBalanceRsp> = {}): TdBankBalanceRsp {
  return {
    request_id: 51,
    account_id: 'account_001',
    bank_id: '1',
    bank_account: '6222020200112233',
    currency_id: 'CNY',
    bank_use_amount: 12345.67,
    bank_fetch_amount: 10000,
    error_id: 0,
    error_msg: '',
    time: 34200,
    ...overrides,
  }
}

const DEFAULTS = {
  bankId: '1',
  bankAccount: '6222020200112233',
  bankPassword: 'BankPass!9',
  futurePassword: 'FundPass!8',
  currency: 'CNY',
} as const

async function fillBank(
  overrides: Partial<Record<keyof typeof DEFAULTS, string>> = {},
): Promise<void> {
  await bodyDom().find('[data-test="td-transfer-bank-id"]').setValue(overrides.bankId ?? DEFAULTS.bankId)
  await bodyDom().find('[data-test="td-transfer-bank-account"]')
    .setValue(overrides.bankAccount ?? DEFAULTS.bankAccount)
  await bodyDom().find('[data-test="td-transfer-bank-password"]')
    .setValue(overrides.bankPassword ?? DEFAULTS.bankPassword)
  await bodyDom().find('[data-test="td-transfer-future-password"]')
    .setValue(overrides.futurePassword ?? DEFAULTS.futurePassword)
  await bodyDom().find('[data-test="td-transfer-currency"]').setValue(overrides.currency ?? DEFAULTS.currency)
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

async function clickQuery(): Promise<void> {
  await bodyDom().find('[data-test="td-bank-balance-query"]').trigger('click')
  await flushPromises()
}

beforeEach(() => {
  setActivePinia(createPinia())
  loginAs(1)
  vi.resetAllMocks()
  resetTdBankBalanceForTest()
  resetOverlayStackForTest()
  localStorage.clear()
  sessionStorage.clear()
  vi.mocked(tdApi.queryBankBalance).mockResolvedValue({ ok: true, request_id: 51 })
  vi.mocked(tdApi.getTransfers).mockResolvedValue({
    available: true,
    trading_day: '20261217',
    online_accounts: [],
    items: [],
    next_cursor: null,
  })
})

afterEach(() => {
  vi.useRealTimers()
  wrapper?.unmount()
  wrapper = null
  // 用例结束确认 Teleport 到 body 的弹窗无残留并兜底清理，避免跨用例 DOM 泄漏（#1119）
  const leaked = document.body.querySelector('[role="dialog"]')
  document.body.innerHTML = ''
  document.body.style.overflow = ''
  resetTdBankBalanceForTest()
  resetOverlayStackForTest()
  expect(leaked, '用例结束时 body 留有残留对话框').toBeNull()
})

describe('TdAccountTransferDialog · 银行余额查询入口与请求', () => {
  it('入金/出金表单都有「查询银行余额」按钮（type=button）；当日流水 tab 不出现', async () => {
    mountDialog()
    const inBtn = bodyDom().find('[data-test="td-bank-balance-query"]')
    expect(inBtn.exists()).toBe(true)
    expect(inBtn.element.tagName).toBe('BUTTON')
    expect(inBtn.attributes('type')).toBe('button')
    expect(inBtn.text()).toBe('查询银行余额')
    expect(inBtn.attributes('disabled')).toBeUndefined()

    await bodyDom().find('[data-test="td-transfer-direction-out"]').trigger('click')
    expect(bodyDom().find('[data-test="td-bank-balance-query"]').exists()).toBe(true)
    expect(bodyDom().find('[data-test="td-bank-balance-query"]').text()).toBe('查询银行余额')

    await bodyDom().find('[data-test="td-transfer-tab-serials"]').trigger('click')
    await flushPromises()
    expect(bodyDom().find('[data-test="td-bank-balance-query"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="td-bank-balance"]').exists()).toBe(false)
  })

  it('点击用当前表单银行字段调 queryBankBalance：body 含六字段，密码只在请求 body、不落盘', async () => {
    mountDialog()
    await fillBank()
    await bodyDom().find('[data-test="td-transfer-cust-type-1"]').trigger('click')
    await clickQuery()

    expect(tdApi.queryBankBalance).toHaveBeenCalledTimes(1)
    expect(tdApi.queryBankBalance).toHaveBeenCalledWith('account_001', {
      bank_id: '1',
      bank_account: '6222020200112233',
      bank_password: 'BankPass!9',
      future_password: 'FundPass!8',
      currency_id: 'CNY',
      cust_type: 1,
    })
    // 密码只出现在请求 body：本地存储为空、页面文本不出现密码
    expect(localStorage.length).toBe(0)
    expect(sessionStorage.length).toBe(0)
    expect(bodyDom().text()).not.toContain('BankPass!9')
    expect(bodyDom().text()).not.toContain('FundPass!8')
  })

  it('查询中：按钮 disabled + aria-busy，状态文本 role=status「正在查询银行余额…」', async () => {
    const pending = deferred<{ ok: true; request_id: number }>()
    vi.mocked(tdApi.queryBankBalance).mockReturnValue(pending.promise)
    mountDialog()
    await fillBank()
    await bodyDom().find('[data-test="td-bank-balance-query"]').trigger('click')
    await nextTick()

    const btn = bodyDom().find('[data-test="td-bank-balance-query"]')
    expect(btn.attributes('disabled')).toBeDefined()
    expect(btn.attributes('aria-busy')).toBe('true')
    const status = bodyDom().find('[data-test="td-bank-balance-status"]')
    expect(status.exists()).toBe(true)
    expect(status.attributes('role')).toBe('status')
    expect(status.text()).toContain('正在查询银行余额…')

    pending.resolve({ ok: true, request_id: 51 })
    await flushPromises()
    expect(bodyDom().find('[data-test="td-bank-balance-query"]').attributes('disabled')).toBeDefined()
  })

  it('字段校验失败：与表单同口径中文原因（role=alert），不发请求', async () => {
    mountDialog()
    await fillBank({ bankPassword: '' })
    await clickQuery()

    expect(tdApi.queryBankBalance).not.toHaveBeenCalled()
    const error = bodyDom().find('[data-test="td-bank-balance-error"]')
    expect(error.exists()).toBe(true)
    expect(error.attributes('role')).toBe('alert')
    expect(error.text()).toBe('请输入银行密码')
    expect(bodyDom().find('[data-test="td-bank-balance-query"]').attributes('disabled')).toBeUndefined()

    await fillBank({ bankPassword: 'x', bankId: '1234' })
    await clickQuery()
    expect(tdApi.queryBankBalance).not.toHaveBeenCalled()
    expect(bodyDom().find('[data-test="td-bank-balance-error"]').text()).toBe('银行代码不能超过 3 字节')
  })

  it('转账确认中/等待结果时表单不可见（无查询入口），避免与转账同时操作', async () => {
    const transferPending = deferred<{ ok: true; request_id: number }>()
    vi.mocked(tdApi.submitTransfer).mockReturnValue(transferPending.promise)
    mountDialog()
    await fillBank()
    await bodyDom().find('[data-test="td-transfer-amount"]').setValue('1000')
    await bodyDom().find('[data-test="td-transfer-next"]').trigger('click')
    await nextTick()
    // 确认步骤不在入金/出金表单内：查询入口随表单一起隐藏
    expect(bodyDom().find('[data-test="td-bank-balance-query"]').exists()).toBe(false)
    await bodyDom().find('[data-test="td-transfer-submit"]').trigger('click')
    await nextTick()

    expect(bodyDom().find('[data-test="td-bank-balance-query"]').exists()).toBe(false)
    transferPending.resolve({ ok: true, request_id: 77 })
    await flushPromises()
    // 等待柜台结果期间同样没有查询入口
    expect(bodyDom().find('[data-test="td-transfer-waiting"]').exists()).toBe(true)
    expect(bodyDom().find('[data-test="td-bank-balance-query"]').exists()).toBe(false)
  })
})

describe('TdAccountTransferDialog · 银行余额查询结果与匹配', () => {
  it('成功：展示银行可用金额、银行可取金额、查询时间 HH:MM:SS；role=status；按钮恢复可点', async () => {
    mountDialog()
    await fillBank()
    await clickQuery()
    expect(tdApi.queryBankBalance).toHaveBeenCalledTimes(1)
    expect(bodyDom().find('[data-test="td-bank-balance-status"]').attributes('role')).toBe('status')

    notifyTdBankBalanceRsp(bankRsp())
    await nextTick()

    const status = bodyDom().find('[data-test="td-bank-balance-status"]')
    expect(status.exists()).toBe(true)
    expect(status.attributes('role')).toBe('status')
    expect(status.text()).toContain('银行可用金额')
    expect(bodyDom().find('[data-test="td-bank-balance-use"]').text()).toBe('12,345.67')
    expect(bodyDom().find('[data-test="td-bank-balance-fetch"]').text()).toBe('10,000.00')
    expect(bodyDom().find('[data-test="td-bank-balance-time"]').text()).toBe('09:30:00')
    expect(bodyDom().find('[data-test="td-bank-balance-query"]').attributes('disabled')).toBeUndefined()
    expect(bodyDom().find('[data-test="td-bank-balance-query"]').attributes('aria-busy')).toBeUndefined()
  })

  it('成功但金额 null、time=-1：金额与时间显示占位 —', async () => {
    mountDialog()
    await fillBank()
    await clickQuery()
    notifyTdBankBalanceRsp(bankRsp({ bank_use_amount: null, bank_fetch_amount: null, time: -1 }))
    await nextTick()

    expect(bodyDom().find('[data-test="td-bank-balance-use"]').text()).toBe('—')
    expect(bodyDom().find('[data-test="td-bank-balance-fetch"]').text()).toBe('—')
    expect(bodyDom().find('[data-test="td-bank-balance-time"]').text()).toBe('—')
  })

  it('失败：优先非空 error_msg（role=alert）；空时用带 error_id 的中文兜底', async () => {
    mountDialog()
    await fillBank()
    await clickQuery()

    notifyTdBankBalanceRsp(bankRsp({
      error_id: 3, error_msg: 'CTP:资金密码错误', bank_use_amount: null, bank_fetch_amount: null, time: -1,
    }))
    await nextTick()
    let error = bodyDom().find('[data-test="td-bank-balance-error"]')
    expect(error.exists()).toBe(true)
    expect(error.attributes('role')).toBe('alert')
    expect(error.text()).toBe('CTP:资金密码错误')
    expect(bodyDom().find('[data-test="td-bank-balance-query"]').attributes('disabled')).toBeUndefined()

    // 新一次查询：空 error_msg → 错误码兜底
    vi.mocked(tdApi.queryBankBalance).mockResolvedValue({ ok: true, request_id: 52 })
    await clickQuery()
    notifyTdBankBalanceRsp(bankRsp({ request_id: 52, error_id: 7, error_msg: '   ' }))
    await nextTick()
    error = bodyDom().find('[data-test="td-bank-balance-error"]')
    expect(error.text()).toBe('银行余额查询失败（错误码 7）')
  })

  it('error_msg 回显本次密码时回落错误码兜底：密码不出现在错误/状态文本与本地存储', async () => {
    const w = mountDialog()
    await fillBank()
    await clickQuery()

    notifyTdBankBalanceRsp(bankRsp({
      error_id: 9,
      error_msg: 'CTP rejected BankPass!9',
      bank_use_amount: null,
      bank_fetch_amount: null,
      time: -1,
    }))
    await nextTick()

    const error = bodyDom().find('[data-test="td-bank-balance-error"]')
    expect(error.text()).toBe('银行余额查询失败（错误码 9）')
    expect(error.text()).not.toContain('BankPass!9')
    expect(bodyDom().text()).not.toContain('BankPass!9')
    expect(bodyDom().text()).not.toContain('FundPass!8')
    expect(localStorage.length).toBe(0)
    expect(sessionStorage.length).toBe(0)
    expect(JSON.stringify(w.html())).not.toContain('BankPass!9')
    expect(JSON.stringify(w.html())).not.toContain('FundPass!8')
  })

  it('只认 account_id + request_id 匹配：request_id=0 / 未知 id / 别的账户不改当前状态', async () => {
    mountDialog()
    await fillBank()
    await clickQuery()

    notifyTdBankBalanceRsp(bankRsp({ request_id: 0, error_id: 5, error_msg: 'no id' }))
    notifyTdBankBalanceRsp(bankRsp({ request_id: 999, error_id: 5, error_msg: 'other id' }))
    notifyTdBankBalanceRsp(bankRsp({ request_id: 51, account_id: 'account_002', error_id: 5, error_msg: 'other account' }))
    await nextTick()

    expect(bodyDom().find('[data-test="td-bank-balance-status"]').text()).toContain('正在查询银行余额…')
    expect(bodyDom().find('[data-test="td-bank-balance-error"]').exists()).toBe(false)

    notifyTdBankBalanceRsp(bankRsp())
    await nextTick()
    expect(bodyDom().find('[data-test="td-bank-balance-use"]').text()).toBe('12,345.67')
  })

  it('重复结果幂等：成功终态后不再被失败的重复结果改写', async () => {
    mountDialog()
    await fillBank()
    await clickQuery()

    notifyTdBankBalanceRsp(bankRsp())
    await nextTick()
    notifyTdBankBalanceRsp(bankRsp({ error_id: 8, error_msg: 'duplicate failure' }))
    notifyTdBankBalanceRsp(bankRsp({ bank_use_amount: 999 }))
    await nextTick()

    expect(bodyDom().find('[data-test="td-bank-balance-error"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="td-bank-balance-use"]').text()).toBe('12,345.67')
  })

  it('10 秒未收到结果：只显示「银行余额查询结果未确认」，不自动重试，按钮可重新查询', async () => {
    mountDialog()
    await fillBank()
    vi.useFakeTimers()
    await clickQuery()
    expect(tdApi.queryBankBalance).toHaveBeenCalledTimes(1)

    await vi.advanceTimersByTimeAsync(TD_BANK_BALANCE_TIMEOUT_MS - 1)
    await nextTick()
    expect(bodyDom().find('[data-test="td-bank-balance-status"]').text()).toContain('正在查询银行余额…')

    await vi.advanceTimersByTimeAsync(1)
    await nextTick()
    const status = bodyDom().find('[data-test="td-bank-balance-status"]')
    expect(status.exists()).toBe(true)
    expect(status.attributes('role')).toBe('status')
    expect(status.text().trim()).toBe('银行余额查询结果未确认')
    expect(bodyDom().find('[data-test="td-bank-balance-error"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="td-bank-balance-query"]').attributes('disabled')).toBeUndefined()

    // 不自动重试
    await vi.advanceTimersByTimeAsync(TD_BANK_BALANCE_TIMEOUT_MS * 3)
    await nextTick()
    expect(tdApi.queryBankBalance).toHaveBeenCalledTimes(1)
    expect(bodyDom().find('[data-test="td-bank-balance-unconfirmed-hint"]').text()).toContain('不会自动重试')

    // 按钮可重新查询
    vi.mocked(tdApi.queryBankBalance).mockResolvedValue({ ok: true, request_id: 52 })
    await clickQuery()
    expect(tdApi.queryBankBalance).toHaveBeenCalledTimes(2)
    expect(bodyDom().find('[data-test="td-bank-balance-status"]').text()).toContain('正在查询银行余额…')
  })

  it('未确认后匹配的迟到结果更新终态一次；之后重复结果不改', async () => {
    mountDialog()
    await fillBank()
    vi.useFakeTimers()
    await clickQuery()
    await vi.advanceTimersByTimeAsync(TD_BANK_BALANCE_TIMEOUT_MS)
    await nextTick()
    expect(bodyDom().find('[data-test="td-bank-balance-status"]').text().trim()).toBe('银行余额查询结果未确认')

    notifyTdBankBalanceRsp(bankRsp())
    await nextTick()
    expect(bodyDom().find('[data-test="td-bank-balance-use"]').text()).toBe('12,345.67')
    expect(bodyDom().find('[data-test="td-bank-balance-time"]').text()).toBe('09:30:00')

    notifyTdBankBalanceRsp(bankRsp({ error_id: 4, error_msg: 'late failure' }))
    await nextTick()
    expect(bodyDom().find('[data-test="td-bank-balance-error"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="td-bank-balance-use"]').text()).toBe('12,345.67')
  })

  it('早到结果（WS 先于 HTTP 响应）：HTTP 返回后立即收口成功，不白等 10 秒', async () => {
    const pending = deferred<{ ok: true; request_id: number }>()
    vi.mocked(tdApi.queryBankBalance).mockReturnValue(pending.promise)
    mountDialog()
    await fillBank()
    await bodyDom().find('[data-test="td-bank-balance-query"]').trigger('click')
    await nextTick()

    notifyTdBankBalanceRsp(bankRsp())
    await nextTick()
    expect(bodyDom().find('[data-test="td-bank-balance-status"]').text()).toContain('正在查询银行余额…')

    vi.useFakeTimers()
    pending.resolve({ ok: true, request_id: 51 })
    await flushPromises()
    await nextTick()

    expect(bodyDom().find('[data-test="td-bank-balance-use"]').text()).toBe('12,345.67')
    await vi.advanceTimersByTimeAsync(TD_BANK_BALANCE_TIMEOUT_MS)
    await nextTick()
    expect(bodyDom().find('[data-test="td-bank-balance-status"]').text()).not.toContain('未确认')
  })

  it('HTTP 200 但 request_id 非正整数：展示失败原因、不进入查询中、不起定时器', async () => {
    vi.mocked(tdApi.queryBankBalance).mockResolvedValue({ ok: true, request_id: 0 })
    mountDialog()
    await fillBank()
    await clickQuery()

    const error = bodyDom().find('[data-test="td-bank-balance-error"]')
    expect(error.exists()).toBe(true)
    expect(error.attributes('role')).toBe('alert')
    expect(error.text()).toBe('银行余额查询失败：服务端未返回有效的请求编号')
    expect(bodyDom().find('[data-test="td-bank-balance-query"]').attributes('disabled')).toBeUndefined()
  })
})

describe('TdAccountTransferDialog · 字段变化、HTTP 失败与清理', () => {
  it('字段变化清空旧成功结果并复位为空闲（按钮可点）', async () => {
    mountDialog()
    await fillBank()
    await clickQuery()
    notifyTdBankBalanceRsp(bankRsp())
    await nextTick()
    expect(bodyDom().find('[data-test="td-bank-balance-use"]').text()).toBe('12,345.67')

    await bodyDom().find('[data-test="td-transfer-bank-id"]').setValue('2')
    await nextTick()
    expect(bodyDom().find('[data-test="td-bank-balance-status"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="td-bank-balance-error"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="td-bank-balance-query"]').attributes('disabled')).toBeUndefined()
  })

  it('字段变化（密码/币种/客户类型）同样清空旧失败与未确认结果', async () => {
    mountDialog()
    await fillBank()
    await clickQuery()
    notifyTdBankBalanceRsp(bankRsp({ error_id: 3, error_msg: 'bad', bank_use_amount: null, bank_fetch_amount: null, time: -1 }))
    await nextTick()
    expect(bodyDom().find('[data-test="td-bank-balance-error"]').exists()).toBe(true)

    await bodyDom().find('[data-test="td-transfer-future-password"]').setValue('Other!7')
    await nextTick()
    expect(bodyDom().find('[data-test="td-bank-balance-error"]').exists()).toBe(false)

    vi.mocked(tdApi.queryBankBalance).mockResolvedValue({ ok: true, request_id: 52 })
    await clickQuery()
    await bodyDom().find('[data-test="td-transfer-cust-type-1"]').trigger('click')
    await nextTick()
    // 在途查询被字段变化作废：状态复位为空闲、按钮恢复可点；旧请求结果不展示
    expect(bodyDom().find('[data-test="td-bank-balance-status"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="td-bank-balance-query"]').attributes('disabled')).toBeUndefined()
    notifyTdBankBalanceRsp(bankRsp({ request_id: 52 }))
    await nextTick()
    expect(bodyDom().find('[data-test="td-bank-balance-status"]').exists()).toBe(false)
  })

  it('查询中字段变化：旧查询作废；新查询遇 409 bank_balance_busy 展示中文原因', async () => {
    const pending = deferred<{ ok: true; request_id: number }>()
    vi.mocked(tdApi.queryBankBalance).mockReturnValueOnce(pending.promise)
    mountDialog()
    await fillBank()
    await bodyDom().find('[data-test="td-bank-balance-query"]').trigger('click')
    await nextTick()
    expect(bodyDom().find('[data-test="td-bank-balance-query"]').attributes('disabled')).toBeDefined()

    await bodyDom().find('[data-test="td-transfer-bank-account"]').setValue('6222020200999999')
    await nextTick()
    expect(bodyDom().find('[data-test="td-bank-balance-status"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="td-bank-balance-query"]').attributes('disabled')).toBeUndefined()

    // 旧 HTTP 响应迟到：已作废，不登记 request_id、不进入查询态
    vi.mocked(tdApi.queryBankBalance).mockRejectedValueOnce(new ApiError(409, {
      error: 'bank balance query in progress',
      code: 'bank_balance_busy',
    }))
    pending.resolve({ ok: true, request_id: 51 })
    await flushPromises()
    expect(bodyDom().find('[data-test="td-bank-balance-status"]').exists()).toBe(false)

    await clickQuery()
    const error = bodyDom().find('[data-test="td-bank-balance-error"]')
    expect(error.exists()).toBe(true)
    expect(error.attributes('role')).toBe('alert')
    expect(error.text()).toBe('已有银行余额查询在途，请稍后重试')
    expect(error.text()).not.toContain('bank_balance_busy')
    expect(bodyDom().find('[data-test="td-bank-balance-query"]').attributes('disabled')).toBeUndefined()
    expect(tdApi.queryBankBalance).toHaveBeenCalledTimes(2)
  })

  it('HTTP 超时：进入未确认（不落 failed），说明可能已到达服务端、不自动重试、按钮可重新查询', async () => {
    mountDialog()
    await fillBank()
    vi.mocked(tdApi.queryBankBalance).mockRejectedValueOnce(new ApiTimeoutError(10_000))
    await clickQuery()

    const status = bodyDom().find('[data-test="td-bank-balance-status"]')
    expect(status.exists()).toBe(true)
    expect(status.attributes('role')).toBe('status')
    expect(status.text()).toContain('查询请求超时，结果未确认')
    expect(status.text()).toContain('请求可能已到达服务端')
    expect(status.text()).toContain('不会自动重试')
    expect(bodyDom().find('[data-test="td-bank-balance-error"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="td-bank-balance-unconfirmed-hint"]').text()).toContain('不会自动重试')
    expect(bodyDom().find('[data-test="td-bank-balance-query"]').attributes('disabled')).toBeUndefined()

    // 不自动重试：仅用户再次点击才发起第二次查询（此处用 403 验证「有 HTTP 状态码仍走 failed」）
    expect(tdApi.queryBankBalance).toHaveBeenCalledTimes(1)
    vi.mocked(tdApi.queryBankBalance).mockRejectedValueOnce(new ApiError(403, {
      error: 'admin required',
      code: 'admin_required',
    }))
    await clickQuery()
    const error = bodyDom().find('[data-test="td-bank-balance-error"]')
    expect(error.exists()).toBe(true)
    expect(error.attributes('role')).toBe('alert')
    expect(error.text()).toBe('需要管理员权限才能查询银行余额')
    expect(bodyDom().find('[data-test="td-bank-balance-status"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="td-bank-balance-query"]').attributes('disabled')).toBeUndefined()
    expect(tdApi.queryBankBalance).toHaveBeenCalledTimes(2)
  })

  it('无状态码无 code 的网络错误：同样进入未确认（不落 failed）', async () => {
    mountDialog()
    await fillBank()
    vi.mocked(tdApi.queryBankBalance).mockRejectedValueOnce(new Error('network down'))
    await clickQuery()

    const status = bodyDom().find('[data-test="td-bank-balance-status"]')
    expect(status.exists()).toBe(true)
    expect(status.attributes('role')).toBe('status')
    expect(status.text()).toContain('查询请求超时，结果未确认')
    expect(bodyDom().find('[data-test="td-bank-balance-error"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="td-bank-balance-query"]').attributes('disabled')).toBeUndefined()
    expect(tdApi.queryBankBalance).toHaveBeenCalledTimes(1)
  })

  it('有 HTTP 状态的失败（403/503）仍走 failed + role=alert', async () => {
    mountDialog()
    await fillBank()
    vi.mocked(tdApi.queryBankBalance).mockRejectedValueOnce(new ApiError(403, {
      error: 'admin required',
      code: 'admin_required',
    }))
    await clickQuery()
    let error = bodyDom().find('[data-test="td-bank-balance-error"]')
    expect(error.exists()).toBe(true)
    expect(error.text()).toBe('需要管理员权限才能查询银行余额')

    vi.mocked(tdApi.queryBankBalance).mockRejectedValueOnce(new ApiError(503, {
      error: 'shm writer not available',
    }))
    await clickQuery()
    error = bodyDom().find('[data-test="td-bank-balance-error"]')
    expect(error.text()).toBe('交易接口服务暂不可用（事件通道未就绪），请稍后重试')
    expect(tdApi.queryBankBalance).toHaveBeenCalledTimes(2)
  })

  it('关闭弹窗/切换账户清空查询状态与定时器；不持久化结果', async () => {
    const w = mountDialog()
    await fillBank()
    vi.useFakeTimers()
    await clickQuery()
    expect(bodyDom().find('[data-test="td-bank-balance-status"]').exists()).toBe(true)

    await w.setProps({ open: false })
    await nextTick()
    expect(bodyDom().find('[data-test="td-bank-balance"]').exists()).toBe(false)

    // 重新打开：空闲、无结果、定时器已清（推进时间不产生未确认）
    await w.setProps({ open: true })
    await nextTick()
    expect(bodyDom().find('[data-test="td-bank-balance-query"]').exists()).toBe(true)
    expect(tdApi.queryBankBalance).toHaveBeenCalledTimes(1)
    await vi.advanceTimersByTimeAsync(TD_BANK_BALANCE_TIMEOUT_MS * 2)
    await nextTick()
    expect(bodyDom().find('[data-test="td-bank-balance-status"]').exists()).toBe(false)
    expect(localStorage.length).toBe(0)
    expect(sessionStorage.length).toBe(0)
  })

  it('切换账户清空旧查询结果；新账户不继承旧结果', async () => {
    const w = mountDialog()
    await fillBank()
    await clickQuery()
    notifyTdBankBalanceRsp(bankRsp())
    await nextTick()
    expect(bodyDom().find('[data-test="td-bank-balance-use"]').exists()).toBe(true)

    await w.setProps({ accountId: 'account_002' })
    await nextTick()
    expect(bodyDom().find('[data-test="td-bank-balance-status"]').exists()).toBe(false)
    expect(localStorage.length).toBe(0)
  })
})
