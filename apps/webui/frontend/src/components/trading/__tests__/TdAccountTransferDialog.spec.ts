import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import { createPinia, setActivePinia } from 'pinia'
import TdAccountTransferDialog from '../TdAccountTransferDialog.vue'
import { tdApi } from '@/api/td'
import { ApiError, ApiTimeoutError } from '@/api/client'
import { resetOverlayStackForTest } from '@/composables/overlayStack'
import { useAuthStore } from '@/stores/auth'
import {
  notifyTdTransferRsp,
  notifyTdTransferRtn,
  resetTdTransferForTest,
  TD_TRANSFER_RTN_TIMEOUT_MS,
} from '@/composables/tdTransfer'
import type { TdTransferDirection, TdTransferRsp, TdTransferSerialRow, TdTransfersResponse } from '@/types/api'

// 交易账户出入金弹窗（#932；契约 rest §2.9.19 / 契约 webui-ws §5 第 22 条）。
// 覆盖：入金/出金切换与默认值、label 配对、基本校验（金额/必填/字节上限）、二次确认与摘要、
// 提交中禁用、HTTP 200 等待态（不当作到账）、RSP 失败、RTN 成功/失败/被冲正、30s 未确认与
// 迟到更新、幂等（account_id+request_id / request_id=0 / 重复）、早到结果、REST 预检与超时/网络、
// 非敏感 localStorage（用户+账户隔离、回填、不串、密码不落盘/不回显/成功关闭清空）、无障碍。

vi.mock('@/api/td', () => ({
  tdApi: { submitTransfer: vi.fn(), getTransfers: vi.fn() },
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

function transferRsp(overrides: Partial<TdTransferRsp> = {}): TdTransferRsp {
  return {
    account_id: 'account_001',
    request_id: 42,
    trade_code: '202001',
    error_id: 0,
    error_msg: '',
    trade_amount: 1000,
    transfer_status: '0',
    time: 34200,
    ...overrides,
  }
}

const DEFAULTS = {
  amount: '1000',
  bankId: '1',
  bankAccount: '6222020200112233',
  bankPassword: 'BankPass!9',
  futurePassword: 'FundPass!8',
  currency: 'CNY',
} as const

const STORAGE_KEY_USER1 = 'dztrader:td-transfer-bank:v1:1'

interface FillOptions {
  direction?: TdTransferDirection
  custType?: 0 | 1
  amount?: string
  bankId?: string
  bankAccount?: string
  bankPassword?: string
  futurePassword?: string
  currency?: string
  toConfirm?: boolean
}

async function fill(w: VueWrapper, options: FillOptions = {}): Promise<void> {
  if (options.direction === 'out') {
    await w.find('[data-test="td-transfer-direction-out"]').trigger('click')
  }
  if (options.custType === 1) {
    await w.find('[data-test="td-transfer-cust-type-1"]').trigger('click')
  }
  await w.find('[data-test="td-transfer-amount"]').setValue(options.amount ?? DEFAULTS.amount)
  await w.find('[data-test="td-transfer-bank-id"]').setValue(options.bankId ?? DEFAULTS.bankId)
  await w.find('[data-test="td-transfer-bank-account"]')
    .setValue(options.bankAccount ?? DEFAULTS.bankAccount)
  await w.find('[data-test="td-transfer-bank-password"]')
    .setValue(options.bankPassword ?? DEFAULTS.bankPassword)
  await w.find('[data-test="td-transfer-future-password"]')
    .setValue(options.futurePassword ?? DEFAULTS.futurePassword)
  await w.find('[data-test="td-transfer-currency"]').setValue(options.currency ?? DEFAULTS.currency)
  if (options.toConfirm !== false) {
    await w.find('[data-test="td-transfer-next"]').trigger('click')
    await nextTick()
  }
}

async function submitToWaiting(w: VueWrapper, requestId = 42): Promise<void> {
  vi.mocked(tdApi.submitTransfer).mockResolvedValue({ ok: true, request_id: requestId })
  await w.find('[data-test="td-transfer-submit"]').trigger('click')
  await flushPromises()
}

async function toWaiting(w: VueWrapper, requestId = 42): Promise<void> {
  await fill(w)
  await submitToWaiting(w, requestId)
  expect(w.find('[data-test="td-transfer-waiting"]').exists()).toBe(true)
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
  setActivePinia(createPinia())
  loginAs(1)
  vi.resetAllMocks()
  resetTdTransferForTest()
  resetOverlayStackForTest()
  localStorage.clear()
  sessionStorage.clear()
})

afterEach(() => {
  vi.useRealTimers()
  wrapper?.unmount()
  wrapper = null
  document.body.innerHTML = ''
  resetTdTransferForTest()
  resetOverlayStackForTest()
})

describe('TdAccountTransferDialog · 表单语义与基本校验', () => {
  it('打开默认入金；label↔input 经 useFieldId 配对；客户类型默认个人；币种默认 CNY；密码字段 type=password', () => {
    const w = mountDialog()

    expect(w.text()).toContain('交易账户出入金')
    expect(w.find('[data-test="td-transfer-account"]').text()).toContain('主账户')
    const inBtn = w.find('[data-test="td-transfer-direction-in"]')
    const outBtn = w.find('[data-test="td-transfer-direction-out"]')
    expect(inBtn.attributes('aria-pressed')).toBe('true')
    expect(outBtn.attributes('aria-pressed')).toBe('false')
    // 方向切换用中性选中态（不引入红涨绿跌色）
    expect(inBtn.classes()).toContain('ds-btn--primary')
    expect(outBtn.classes()).toContain('ds-btn--secondary')
    expect(outBtn.classes()).not.toContain('ds-btn--danger')
    expect(w.find('[data-test="td-transfer-direction-hint"]').text()).toContain('银行账户转入期货账户')
    expect(w.find('[data-test="td-transfer-direction-hint"]').text()).toContain('202001')

    const amountInput = w.find('[data-test="td-transfer-amount"]')
    expect(amountInput.attributes('inputmode')).toBe('decimal')
    const bankPwd = w.find('[data-test="td-transfer-bank-password"]')
    const futurePwd = w.find('[data-test="td-transfer-future-password"]')
    expect(bankPwd.attributes('type')).toBe('password')
    expect(futurePwd.attributes('type')).toBe('password')
    expect(bankPwd.attributes('autocomplete')).toBe('off')
    expect(futurePwd.attributes('autocomplete')).toBe('off')

    const labels = w.findAll('label')
    expect(labels.map(label => label.text()))
      .toEqual(['金额', '银行代码', '银行账号', '银行密码', '资金密码', '币种'])
    const ids: string[] = []
    for (const label of labels) {
      const forId = label.attributes('for')
      expect(forId, 'label 缺少 for').toBeTruthy()
      ids.push(forId!)
      const target = w.find(`[id="${forId}"]`)
      expect(target.exists(), `label for=${forId} 未关联控件`).toBe(true)
      expect(target.element.tagName).toBe('INPUT')
    }
    expect(new Set(ids).size).toBe(6)

    expect(w.find('[data-test="td-transfer-cust-type-0"]').attributes('aria-pressed')).toBe('true')
    expect(w.find('[data-test="td-transfer-cust-type-1"]').attributes('aria-pressed')).toBe('false')
    expect((w.find('[data-test="td-transfer-currency"]').element as HTMLInputElement).value).toBe('CNY')

    const groups = w.findAll('[role="group"]')
    expect(groups).toHaveLength(2)
    const groupLabels = groups.map(group => {
      const labelledby = group.attributes('aria-labelledby')
      expect(labelledby).toBeTruthy()
      const labelEl = w.find(`[id="${labelledby}"]`)
      expect(labelEl.exists(), `aria-labelledby=${labelledby} 未指向元素`).toBe(true)
      return labelEl.text()
    })
    // #933：顶部由「资金方向」两项扩为「入金/出金/当日流水」三项，组标签相应改为「操作类型」
    expect(groupLabels).toEqual(['操作类型', '客户类型'])
  })

  it('切换出金与客户类型：选中态与提示更新，表单值保留', async () => {
    const w = mountDialog()
    await fill(w, { toConfirm: false, amount: '88.5' })

    await w.find('[data-test="td-transfer-direction-out"]').trigger('click')
    expect(w.find('[data-test="td-transfer-direction-out"]').attributes('aria-pressed')).toBe('true')
    expect(w.find('[data-test="td-transfer-direction-in"]').attributes('aria-pressed')).toBe('false')
    expect(w.find('[data-test="td-transfer-direction-hint"]').text()).toContain('期货账户转出至银行账户')
    expect(w.find('[data-test="td-transfer-direction-hint"]').text()).toContain('202002')
    expect((w.find('[data-test="td-transfer-amount"]').element as HTMLInputElement).value).toBe('88.5')

    await w.find('[data-test="td-transfer-cust-type-1"]').trigger('click')
    expect(w.find('[data-test="td-transfer-cust-type-1"]').attributes('aria-pressed')).toBe('true')
    expect(w.find('[data-test="td-transfer-cust-type-0"]').attributes('aria-pressed')).toBe('false')
  })

  it('金额校验：空/0/负/三位小数/非数字在「下一步」本地拦下（role=alert），不发请求', async () => {
    const w = mountDialog()
    await fill(w, { amount: '', toConfirm: false })
    await w.find('[data-test="td-transfer-next"]').trigger('click')
    expect(w.find('[data-test="td-transfer-error"]').attributes('role')).toBe('alert')
    expect(w.find('[data-test="td-transfer-error"]').text()).toContain('请输入转账金额')

    const cases: ReadonlyArray<{ amount: string; message: string }> = [
      { amount: '0', message: '金额必须大于 0' },
      { amount: '0.00', message: '金额必须大于 0' },
      { amount: '-5', message: '金额格式不正确' },
      { amount: '1.234', message: '金额格式不正确' },
      { amount: 'abc', message: '金额格式不正确' },
      { amount: '1e3', message: '金额格式不正确' },
    ]
    for (const item of cases) {
      await fill(w, { amount: item.amount, toConfirm: false })
      await w.find('[data-test="td-transfer-next"]').trigger('click')
      const error = w.find('[data-test="td-transfer-error"]')
      expect(error.exists()).toBe(true)
      expect(error.attributes('role')).toBe('alert')
      expect(error.text()).toContain(item.message)
      expect(w.find('[data-test="td-transfer-submit"]').exists()).toBe(false)
      expect(tdApi.submitTransfer).not.toHaveBeenCalled()
    }
  })

  it('必填校验：逐个缺失字段本地拦下，不发请求', async () => {
    const w = mountDialog()
    const cases: ReadonlyArray<{ options: FillOptions; message: string }> = [
      { options: { bankId: '' }, message: '请输入银行代码' },
      { options: { bankAccount: '' }, message: '请输入银行账号' },
      { options: { bankPassword: '' }, message: '请输入银行密码' },
      { options: { futurePassword: '' }, message: '请输入资金密码' },
      { options: { currency: '' }, message: '请输入币种' },
    ]
    for (const item of cases) {
      await fill(w, { ...item.options, toConfirm: false })
      await w.find('[data-test="td-transfer-next"]').trigger('click')
      const error = w.find('[data-test="td-transfer-error"]')
      expect(error.exists()).toBe(true)
      expect(error.text()).toContain(item.message)
      expect(w.find('[data-test="td-transfer-submit"]').exists()).toBe(false)
    }
    expect(tdApi.submitTransfer).not.toHaveBeenCalled()
  })

  it('协议字节上限（bank_id≤3 / bank_account≤40 / 密码≤40 / currency_id≤3）本地拦截；错误文案不含密码值', async () => {
    const w = mountDialog()
    const long = 'a'.repeat(41)
    const cases: ReadonlyArray<{ options: FillOptions; message: string }> = [
      { options: { bankId: 'abcd' }, message: '银行代码不能超过 3 字节' },
      { options: { bankId: '银行' }, message: '银行代码不能超过 3 字节' },
      { options: { bankAccount: long }, message: '银行账号不能超过 40 字节' },
      { options: { bankPassword: long }, message: '银行密码不能超过 40 字节' },
      { options: { futurePassword: long }, message: '资金密码不能超过 40 字节' },
      { options: { currency: 'USDD' }, message: '币种不能超过 3 字节' },
    ]
    for (const item of cases) {
      await fill(w, { ...item.options, toConfirm: false })
      await w.find('[data-test="td-transfer-next"]').trigger('click')
      const error = w.find('[data-test="td-transfer-error"]')
      expect(error.exists()).toBe(true)
      expect(error.attributes('role')).toBe('alert')
      expect(error.text()).toContain(item.message)
      expect(error.text()).not.toContain(DEFAULTS.bankPassword)
      expect(error.text()).not.toContain(DEFAULTS.futurePassword)
      expect(error.text()).not.toContain(long)
      expect(w.find('[data-test="td-transfer-submit"]').exists()).toBe(false)
    }
    expect(tdApi.submitTransfer).not.toHaveBeenCalled()
  })
})

describe('TdAccountTransferDialog · 二次确认与提交', () => {
  it('确认摘要含方向/金额/银行/客户类型/币种且不含密码；返回修改不请求；确认后调用 submitTransfer 并进入等待态', async () => {
    const w = mountDialog()
    await fill(w)

    const summary = w.find('[data-test="td-transfer-confirm-summary"]')
    expect(summary.exists()).toBe(true)
    expect(summary.text()).toContain('入金')
    expect(summary.text()).toContain('1000')
    expect(summary.text()).toContain('CNY')
    expect(summary.text()).toContain('1')
    expect(summary.text()).toContain('6222020200112233')
    expect(summary.text()).toContain('个人')
    expect(w.find('[data-test="td-transfer-confirm-impact"]').attributes('role')).toBe('status')
    expect(w.find('[data-test="td-transfer-dialog"]').text()).not.toContain(DEFAULTS.bankPassword)
    expect(w.find('[data-test="td-transfer-dialog"]').text()).not.toContain(DEFAULTS.futurePassword)
    expect(tdApi.submitTransfer).not.toHaveBeenCalled()

    // 返回修改：保留输入、回到表单，不发请求
    await w.find('[data-test="td-transfer-back"]').trigger('click')
    await nextTick()
    expect(w.find('[data-test="td-transfer-next"]').exists()).toBe(true)
    expect((w.find('[data-test="td-transfer-amount"]').element as HTMLInputElement).value).toBe('1000')
    expect(tdApi.submitTransfer).not.toHaveBeenCalled()

    await w.find('[data-test="td-transfer-next"]').trigger('click')
    await nextTick()
    vi.mocked(tdApi.submitTransfer).mockResolvedValue({ ok: true, request_id: 42 })
    await w.find('[data-test="td-transfer-submit"]').trigger('click')
    await flushPromises()

    expect(tdApi.submitTransfer).toHaveBeenCalledTimes(1)
    expect(tdApi.submitTransfer).toHaveBeenCalledWith('account_001', {
      direction: 'in',
      amount: 1000,
      bank_id: '1',
      bank_account: '6222020200112233',
      bank_password: DEFAULTS.bankPassword,
      future_password: DEFAULTS.futurePassword,
      currency_id: 'CNY',
      cust_type: 0,
    })
    const waiting = w.find('[data-test="td-transfer-waiting"]')
    expect(waiting.exists()).toBe(true)
    expect(waiting.attributes('role')).toBe('status')
    expect(waiting.text()).toContain('已提交，等待柜台/银行结果')
    expect(w.text()).toContain('30 秒内未收到结果会提示')
    // HTTP 200 不当作到账：不出现成功终态
    expect(w.find('[data-test="td-transfer-result"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-dialog"]').text()).not.toContain('转账成功')
  })

  it('出金 + 机构 + 自定义币种/金额：摘要与请求体同值（amount 为数字）', async () => {
    const w = mountDialog()
    await fill(w, {
      direction: 'out',
      custType: 1,
      currency: 'USD',
      amount: '100.50',
      bankId: '2',
      bankAccount: '6222000000000002',
    })

    const summary = w.find('[data-test="td-transfer-confirm-summary"]')
    expect(summary.text()).toContain('出金')
    expect(summary.text()).toContain('100.50')
    expect(summary.text()).toContain('USD')
    expect(summary.text()).toContain('机构')
    expect(summary.text()).toContain('6222000000000002')

    vi.mocked(tdApi.submitTransfer).mockResolvedValue({ ok: true, request_id: 51 })
    await w.find('[data-test="td-transfer-submit"]').trigger('click')
    await flushPromises()

    expect(tdApi.submitTransfer).toHaveBeenCalledWith('account_001', {
      direction: 'out',
      amount: 100.5,
      bank_id: '2',
      bank_account: '6222000000000002',
      bank_password: DEFAULTS.bankPassword,
      future_password: DEFAULTS.futurePassword,
      currency_id: 'USD',
      cust_type: 1,
    })
  })

  it('提交中禁用防重入：按钮禁用、aria-busy、重复点击/关闭/Esc 均被忽略', async () => {
    const pendingRequest = deferred<{ ok: true; request_id: number }>()
    vi.mocked(tdApi.submitTransfer).mockImplementation(() => pendingRequest.promise)
    const w = mountDialog()
    await fill(w)

    await w.find('[data-test="td-transfer-submit"]').trigger('click')
    expect(w.find('[data-test="td-transfer-submit"]').attributes('disabled')).toBeDefined()
    expect(w.find('[data-test="td-transfer-submit"]').text()).toContain('提交中')
    expect(w.find('[data-test="td-transfer-back"]').attributes('disabled')).toBeDefined()
    expect(w.find('[data-test="td-transfer-dialog"]').attributes('aria-busy')).toBe('true')
    expect(w.find('[data-test="td-transfer-dialog"]').attributes('data-step')).toBe('submitting')

    await w.find('[data-test="td-transfer-submit"]').trigger('click')
    await w.find('.ds-dialog__close').trigger('click')
    document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape' }))
    await nextTick()
    expect(tdApi.submitTransfer).toHaveBeenCalledTimes(1)
    expect(w.emitted('close')).toBeUndefined()

    pendingRequest.resolve({ ok: true, request_id: 42 })
    await flushPromises()
    expect(w.find('[data-test="td-transfer-waiting"]').exists()).toBe(true)
  })

  it('HTTP 200 但 request_id 非法（0）：进入失败终态，不进入等待', async () => {
    const w = mountDialog()
    await fill(w)
    vi.mocked(tdApi.submitTransfer).mockResolvedValue({ ok: true, request_id: 0 })
    await w.find('[data-test="td-transfer-submit"]').trigger('click')
    await flushPromises()

    const error = w.find('[data-test="td-transfer-error"]')
    expect(error.exists()).toBe(true)
    expect(error.attributes('role')).toBe('alert')
    expect(error.text()).toContain('服务端未返回有效的请求编号')
    expect(w.find('[data-test="td-transfer-waiting"]').exists()).toBe(false)
  })
})

describe('TdAccountTransferDialog · WS 结果与终态', () => {
  it('RSP 失败立即失败并展示 error_msg（role=alert），清空密码字段、不自动关闭', async () => {
    const w = mountDialog()
    await toWaiting(w, 42)
    notifyTdTransferRsp(transferRsp({ request_id: 42, error_id: 3, error_msg: 'CTP:银行密码错误' }))
    await nextTick()

    const error = w.find('[data-test="td-transfer-error"]')
    expect(error.exists()).toBe(true)
    expect(error.attributes('role')).toBe('alert')
    expect(error.text()).toBe('CTP:银行密码错误')
    expect(w.find('[data-test="td-transfer-result"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-waiting"]').exists()).toBe(false)
    expect(w.findAll('input')).toHaveLength(0)
    expect(w.emitted('close')).toBeUndefined()
    expect(tdApi.submitTransfer).toHaveBeenCalledTimes(1)
  })

  it('RSP error_msg 为空用带错误码的中文兜底；error_msg 回显密码值时同样回落兜底', async () => {
    const w = mountDialog()
    await toWaiting(w, 43)
    notifyTdTransferRsp(transferRsp({ request_id: 43, error_id: 1, error_msg: '' }))
    await nextTick()
    expect(w.find('[data-test="td-transfer-error"]').text()).toBe('转账失败（错误码 1）')

    const w2 = mountDialog({ accountId: 'account_002' })
    await toWaiting(w2, 44)
    notifyTdTransferRsp(transferRsp({
      account_id: 'account_002',
      request_id: 44,
      error_id: 2,
      error_msg: `rejected ${DEFAULTS.bankPassword} ${DEFAULTS.futurePassword}`,
    }))
    await nextTick()
    const error = w2.find('[data-test="td-transfer-error"]')
    expect(error.text()).toBe('转账失败（错误码 2）')
    expect(w2.text()).not.toContain(DEFAULTS.bankPassword)
    expect(w2.text()).not.toContain(DEFAULTS.futurePassword)
  })

  it('RSP error_id==0 不当作成功：忽略且不解除超时', async () => {
    const w = mountDialog()
    await fill(w)
    vi.useFakeTimers()
    await submitToWaiting(w, 45)

    notifyTdTransferRsp(transferRsp({ request_id: 45, error_id: 0, error_msg: '' }))
    await nextTick()
    expect(w.find('[data-test="td-transfer-waiting"]').exists()).toBe(true)
    expect(w.find('[data-test="td-transfer-result"]').exists()).toBe(false)

    await vi.advanceTimersByTimeAsync(TD_TRANSFER_RTN_TIMEOUT_MS)
    await nextTick()
    expect(w.find('[data-test="td-transfer-unconfirmed"]').exists()).toBe(true)
  })

  it('RTN 成功更新终态（role=status），清空密码字段、不自动关闭；错账户/错编号/0 不改状态，重复结果幂等', async () => {
    const w = mountDialog()
    await toWaiting(w, 42)

    // 不匹配结果一律忽略
    notifyTdTransferRtn(transferRsp({ request_id: 42, account_id: 'account_999' }))
    notifyTdTransferRtn(transferRsp({ request_id: 43, account_id: 'account_001', error_id: 5, error_msg: 'wrong id' }))
    notifyTdTransferRsp(transferRsp({ request_id: 0, account_id: 'account_001', error_id: 5, error_msg: 'no id' }))
    await nextTick()
    expect(w.find('[data-test="td-transfer-waiting"]').exists()).toBe(true)
    expect(w.find('[data-test="td-transfer-result"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-error"]').exists()).toBe(false)

    notifyTdTransferRtn(transferRsp({ request_id: 42, error_id: 0, transfer_status: '0' }))
    await nextTick()
    const result = w.find('[data-test="td-transfer-result"]')
    expect(result.exists()).toBe(true)
    expect(result.attributes('role')).toBe('status')
    expect(result.text()).toContain('转账成功')
    expect(result.text()).toContain('入金')
    expect(result.text()).toContain('1000')
    expect(result.text()).toContain('CNY')
    expect(w.findAll('input')).toHaveLength(0)
    expect(w.emitted('close')).toBeUndefined()

    // 终态后的重复/迟到失败结果不再改终态
    notifyTdTransferRtn(transferRsp({ request_id: 42, error_id: 5, error_msg: 'late failure' }))
    notifyTdTransferRsp(transferRsp({ request_id: 42, error_id: 5, error_msg: 'late rsp failure' }))
    await nextTick()
    expect(w.find('[data-test="td-transfer-result"]').exists()).toBe(true)
    expect(w.find('[data-test="td-transfer-error"]').exists()).toBe(false)
    expect(tdApi.submitTransfer).toHaveBeenCalledTimes(1)
  })

  it('RTN 失败（error_id != 0）展示 error_msg 优先 / 空时错误码兜底', async () => {
    const w = mountDialog()
    await toWaiting(w, 42)
    notifyTdTransferRtn(transferRsp({ request_id: 42, error_id: 3, error_msg: 'CTP:银行账户冻结' }))
    await nextTick()
    const error = w.find('[data-test="td-transfer-error"]')
    expect(error.attributes('role')).toBe('alert')
    expect(error.text()).toBe('CTP:银行账户冻结')
    expect(w.find('[data-test="td-transfer-result"]').exists()).toBe(false)

    const w2 = mountDialog({ accountId: 'account_002' })
    await toWaiting(w2, 43)
    notifyTdTransferRtn(transferRsp({
      account_id: 'account_002', request_id: 43, error_id: 5, error_msg: '   ',
    }))
    await nextTick()
    expect(w2.find('[data-test="td-transfer-error"]').text()).toBe('转账失败（错误码 5）')
  })

  it('RTN 被冲正（transfer_status="1"）：无论 error_id 是否为 0 均失败并标注「被冲正」', async () => {
    const w = mountDialog()
    await toWaiting(w, 42)
    notifyTdTransferRtn(transferRsp({ request_id: 42, error_id: 0, transfer_status: '1', error_msg: '' }))
    await nextTick()
    const reversal = w.find('[data-test="td-transfer-error"]')
    expect(reversal.attributes('role')).toBe('alert')
    expect(reversal.text()).toContain('被冲正')
    expect(reversal.text()).toContain('错误码 0')
    expect(w.find('[data-test="td-transfer-result"]').exists()).toBe(false)

    const w2 = mountDialog({ accountId: 'account_002' })
    await toWaiting(w2, 43)
    notifyTdTransferRtn(transferRsp({
      account_id: 'account_002', request_id: 43, error_id: 0, transfer_status: '1', error_msg: '银行冲正',
    }))
    await nextTick()
    expect(w2.find('[data-test="td-transfer-error"]').text()).toBe('转账被冲正：银行冲正')
  })

  it('30 秒未收到 RTN：显示结果未确认、不自动重试不自动关闭；迟到匹配结果可更新终态一次，重复幂等', async () => {
    const w = mountDialog()
    await fill(w)
    vi.useFakeTimers()
    await submitToWaiting(w, 42)
    expect(w.find('[data-test="td-transfer-waiting"]').exists()).toBe(true)

    await vi.advanceTimersByTimeAsync(TD_TRANSFER_RTN_TIMEOUT_MS - 1)
    await nextTick()
    expect(w.find('[data-test="td-transfer-waiting"]').exists()).toBe(true)
    expect(w.find('[data-test="td-transfer-unconfirmed"]').exists()).toBe(false)

    await vi.advanceTimersByTimeAsync(1)
    await nextTick()
    const unconfirmed = w.find('[data-test="td-transfer-unconfirmed"]')
    expect(unconfirmed.exists()).toBe(true)
    expect(unconfirmed.attributes('role')).toBe('status')
    expect(unconfirmed.text()).toContain('结果未确认')
    expect(unconfirmed.text()).toContain('30 秒内未收到柜台/银行转账结果')
    expect(unconfirmed.text()).toContain('请到转账流水/资金面板核对')
    expect(unconfirmed.text()).toContain('不会自动重试')
    expect(w.find('.ds-dialog').exists()).toBe(true)
    expect(w.emitted('close')).toBeUndefined()
    expect(tdApi.submitTransfer).toHaveBeenCalledTimes(1)

    // 迟到的匹配 RTN 仍可更新终态一次
    notifyTdTransferRtn(transferRsp({ request_id: 42, error_id: 0, transfer_status: '0' }))
    await nextTick()
    expect(w.find('[data-test="td-transfer-result"]').exists()).toBe(true)
    expect(w.find('[data-test="td-transfer-unconfirmed"]').exists()).toBe(false)

    // 重复结果幂等：不再改终态、也不重发请求
    notifyTdTransferRtn(transferRsp({ request_id: 42, error_id: 3, error_msg: 'late failure' }))
    await nextTick()
    expect(w.find('[data-test="td-transfer-result"]').exists()).toBe(true)
    expect(w.find('[data-test="td-transfer-error"]').exists()).toBe(false)
    expect(tdApi.submitTransfer).toHaveBeenCalledTimes(1)
  })

  it('未确认后迟到 RSP 失败仍可更新终态一次；之后重复结果不再改', async () => {
    const w = mountDialog()
    await fill(w)
    vi.useFakeTimers()
    await submitToWaiting(w, 42)
    await vi.advanceTimersByTimeAsync(TD_TRANSFER_RTN_TIMEOUT_MS)
    await nextTick()
    expect(w.find('[data-test="td-transfer-unconfirmed"]').exists()).toBe(true)

    notifyTdTransferRsp(transferRsp({ request_id: 42, error_id: 4, error_msg: 'late rsp failure' }))
    await nextTick()
    const error = w.find('[data-test="td-transfer-error"]')
    expect(error.exists()).toBe(true)
    expect(error.attributes('role')).toBe('alert')
    expect(error.text()).toBe('late rsp failure')
    expect(w.find('[data-test="td-transfer-unconfirmed"]').exists()).toBe(false)

    notifyTdTransferRtn(transferRsp({ request_id: 42, error_id: 0, transfer_status: '0' }))
    await nextTick()
    expect(w.find('[data-test="td-transfer-error"]').exists()).toBe(true)
    expect(w.find('[data-test="td-transfer-result"]').exists()).toBe(false)
  })
})

describe('TdAccountTransferDialog · 早到结果（WS 先于 HTTP 响应）', () => {
  it('早到 RTN 成功：HTTP 返回后立即收口为成功终态，不白等 30 秒', async () => {
    const pendingRequest = deferred<{ ok: true; request_id: number }>()
    vi.mocked(tdApi.submitTransfer).mockImplementation(() => pendingRequest.promise)
    const w = mountDialog()
    await fill(w)
    vi.useFakeTimers()
    await w.find('[data-test="td-transfer-submit"]').trigger('click')

    // HTTP 尚未返回：早到结果暂存，不直接改终态
    notifyTdTransferRtn(transferRsp({ request_id: 77, error_id: 0, transfer_status: '0' }))
    await nextTick()
    expect(w.find('[data-test="td-transfer-result"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-submit"]').attributes('disabled')).toBeDefined()

    pendingRequest.resolve({ ok: true, request_id: 77 })
    await flushPromises()
    await nextTick()
    expect(w.find('[data-test="td-transfer-result"]').exists()).toBe(true)
    expect(w.find('[data-test="td-transfer-waiting"]').exists()).toBe(false)

    await vi.advanceTimersByTimeAsync(TD_TRANSFER_RTN_TIMEOUT_MS)
    await nextTick()
    expect(w.find('[data-test="td-transfer-unconfirmed"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-result"]').exists()).toBe(true)
  })

  it('早到 RSP 失败：HTTP 返回后立即失败终态', async () => {
    const pendingRequest = deferred<{ ok: true; request_id: number }>()
    vi.mocked(tdApi.submitTransfer).mockImplementation(() => pendingRequest.promise)
    const w = mountDialog()
    await fill(w)
    await w.find('[data-test="td-transfer-submit"]').trigger('click')

    notifyTdTransferRsp(transferRsp({ request_id: 78, error_id: 2, error_msg: 'early bank reject' }))
    await nextTick()
    expect(w.find('[data-test="td-transfer-error"]').exists()).toBe(false)

    pendingRequest.resolve({ ok: true, request_id: 78 })
    await flushPromises()
    await nextTick()
    const error = w.find('[data-test="td-transfer-error"]')
    expect(error.exists()).toBe(true)
    expect(error.text()).toBe('early bank reject')
    expect(w.find('[data-test="td-transfer-waiting"]').exists()).toBe(false)
  })

  it('早到结果属于别的 request_id：HTTP 返回后不认领，仍进入等待并按超时收口', async () => {
    const pendingRequest = deferred<{ ok: true; request_id: number }>()
    vi.mocked(tdApi.submitTransfer).mockImplementation(() => pendingRequest.promise)
    const w = mountDialog()
    await fill(w)
    vi.useFakeTimers()
    await w.find('[data-test="td-transfer-submit"]').trigger('click')
    notifyTdTransferRtn(transferRsp({ request_id: 77, error_id: 0, transfer_status: '0' }))

    pendingRequest.resolve({ ok: true, request_id: 79 })
    await flushPromises()
    await nextTick()
    expect(w.find('[data-test="td-transfer-waiting"]').exists()).toBe(true)
    expect(w.find('[data-test="td-transfer-result"]').exists()).toBe(false)

    await vi.advanceTimersByTimeAsync(TD_TRANSFER_RTN_TIMEOUT_MS)
    await nextTick()
    expect(w.find('[data-test="td-transfer-unconfirmed"]').exists()).toBe(true)
  })
})

describe('TdAccountTransferDialog · REST 预检失败与 HTTP 超时/网络错误', () => {
  const REST_ERROR_CASES: ReadonlyArray<{
    status: number
    body: { error: string; code?: string }
    expected: string
  }> = [
    { status: 403, body: { error: 'admin required', code: 'admin_required' }, expected: '管理员' },
    { status: 403, body: { error: 'forbidden' }, expected: '管理员' },
    { status: 404, body: { error: 'account not found', code: 'account_not_found' }, expected: '不存在' },
    { status: 409, body: { error: 'td gateway not running', code: 'gateway_not_running' }, expected: '未运行' },
    { status: 409, body: { error: 'account offline', code: 'account_offline' }, expected: '未就绪' },
    { status: 503, body: { error: 'shm writer not available' }, expected: '暂不可用' },
    { status: 400, body: { error: 'bad request' }, expected: '不合法' },
    { status: 401, body: { error: 'unauthorized' }, expected: '登录已失效' },
  ]

  it.each(REST_ERROR_CASES)('REST 预检失败 $status（$expected）：映射中文、不回显英文 error/机器码，退回表单可修正', async ({ status, body, expected }) => {
    vi.mocked(tdApi.submitTransfer).mockRejectedValue(new ApiError(status, body))
    const w = mountDialog()
    await fill(w)
    await w.find('[data-test="td-transfer-submit"]').trigger('click')
    await flushPromises()

    const error = w.find('[data-test="td-transfer-error"]')
    expect(error.exists()).toBe(true)
    expect(error.attributes('role')).toBe('alert')
    expect(error.text()).toContain(expected)
    expect(error.text()).not.toContain(body.error)
    if (body.code !== undefined) expect(error.text()).not.toContain(body.code)
    expect(w.find('[data-test="td-transfer-next"]').exists()).toBe(true)
    expect(tdApi.submitTransfer).toHaveBeenCalledTimes(1)
  })

  it('网络层失败（无响应）：按结果未确认处理而非失败；不自动重试、不关闭、不回显底层英文', async () => {
    vi.mocked(tdApi.submitTransfer).mockRejectedValue(new Error('Failed to fetch'))
    const w = mountDialog()
    await fill(w)
    await w.find('[data-test="td-transfer-submit"]').trigger('click')
    await flushPromises()

    const unconfirmed = w.find('[data-test="td-transfer-unconfirmed"]')
    expect(unconfirmed.exists()).toBe(true)
    expect(unconfirmed.attributes('role')).toBe('status')
    expect(unconfirmed.text()).toContain('结果未确认')
    expect(unconfirmed.text()).toContain('请到转账流水/资金面板核对')
    expect(unconfirmed.text()).not.toContain('失败')
    expect(w.text()).not.toContain('Failed to fetch')
    expect(w.find('[data-test="td-transfer-submit"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-next"]').exists()).toBe(false)
    expect(tdApi.submitTransfer).toHaveBeenCalledTimes(1)
    expect(w.emitted('close')).toBeUndefined()
  })

  it('HTTP 超时（ApiTimeoutError）：只说结果未确认，不判失败、不自动重试', async () => {
    vi.mocked(tdApi.submitTransfer).mockRejectedValue(new ApiTimeoutError(10_000))
    const w = mountDialog()
    await fill(w)
    await w.find('[data-test="td-transfer-submit"]').trigger('click')
    await flushPromises()

    const unconfirmed = w.find('[data-test="td-transfer-unconfirmed"]')
    expect(unconfirmed.exists()).toBe(true)
    expect(unconfirmed.attributes('role')).toBe('status')
    expect(unconfirmed.text()).toContain('超时')
    expect(unconfirmed.text()).toContain('结果未确认')
    expect(unconfirmed.text()).not.toContain('失败')
    expect(w.find('[data-test="td-transfer-error"]').exists()).toBe(false)
    expect(tdApi.submitTransfer).toHaveBeenCalledTimes(1)
    expect(w.emitted('close')).toBeUndefined()
  })
})

describe('TdAccountTransferDialog · 非敏感 localStorage 与密码安全', () => {
  it('HTTP 200 后按用户+账户只保存四项非敏感字段；密码不落任何存储/DOM/console；成功与关闭清空密码', async () => {
    const secrets = [DEFAULTS.bankPassword, DEFAULTS.futurePassword]
    const consoleSpies = [
      vi.spyOn(console, 'log'),
      vi.spyOn(console, 'warn'),
      vi.spyOn(console, 'error'),
      vi.spyOn(console, 'info'),
    ]
    try {
      const w = mountDialog()
      await toWaiting(w, 42)

      const stored = localStorage.getItem(STORAGE_KEY_USER1)
      expect(stored).not.toBeNull()
      const parsed = JSON.parse(stored!) as Record<string, Record<string, unknown>>
      expect(parsed).toEqual({
        account_001: {
          bank_id: '1',
          bank_account: '6222020200112233',
          currency_id: 'CNY',
          cust_type: 0,
        },
      })
      expect(Object.keys(parsed.account_001).sort())
        .toEqual(['bank_account', 'bank_id', 'currency_id', 'cust_type'])
      for (const secret of secrets) {
        expect(stored!).not.toContain(secret)
        expect(w.text()).not.toContain(secret)
      }
      expect(sessionStorage.length).toBe(0)

      notifyTdTransferRtn(transferRsp({ request_id: 42, error_id: 0, transfer_status: '0' }))
      await nextTick()
      const result = w.find('[data-test="td-transfer-result"]')
      expect(result.exists()).toBe(true)
      expect(result.attributes('role')).toBe('status')
      expect(w.findAll('input')).toHaveLength(0)
      for (const spy of consoleSpies) {
        for (const call of spy.mock.calls) {
          expect(JSON.stringify(call)).not.toContain(secrets[0])
          expect(JSON.stringify(call)).not.toContain(secrets[1])
        }
      }

      // 关闭 → 重开：非敏感四项回填、密码字段清空、结果不残留
      await w.find('[data-test="td-transfer-close"]').trigger('click')
      expect(w.emitted('close')).toBeTruthy()
      await w.setProps({ open: false })
      await w.setProps({ open: true })
      await nextTick()
      expect(w.find('[data-test="td-transfer-result"]').exists()).toBe(false)
      expect((w.find('[data-test="td-transfer-amount"]').element as HTMLInputElement).value).toBe('')
      expect((w.find('[data-test="td-transfer-bank-id"]').element as HTMLInputElement).value).toBe('1')
      expect((w.find('[data-test="td-transfer-bank-account"]').element as HTMLInputElement).value)
        .toBe('6222020200112233')
      expect((w.find('[data-test="td-transfer-currency"]').element as HTMLInputElement).value).toBe('CNY')
      expect(w.find('[data-test="td-transfer-cust-type-0"]').attributes('aria-pressed')).toBe('true')
      expect((w.find('[data-test="td-transfer-bank-password"]').element as HTMLInputElement).value).toBe('')
      expect((w.find('[data-test="td-transfer-future-password"]').element as HTMLInputElement).value).toBe('')
      expect(w.find('[data-test="td-transfer-direction-in"]').attributes('aria-pressed')).toBe('true')
    } finally {
      for (const spy of consoleSpies) spy.mockRestore()
    }
  })

  it('关闭等待中弹窗：清定时器、取消订阅、密码清空；之后迟到匹配结果不改状态', async () => {
    const w = mountDialog()
    await fill(w)
    vi.useFakeTimers()
    await submitToWaiting(w, 42)
    expect(w.find('[data-test="td-transfer-waiting"]').exists()).toBe(true)

    await w.find('[data-test="td-transfer-close"]').trigger('click')
    expect(w.emitted('close')).toBeTruthy()
    await w.setProps({ open: false })
    await nextTick()
    notifyTdTransferRtn(transferRsp({ request_id: 42, error_id: 0, transfer_status: '0' }))
    await nextTick()
    await vi.advanceTimersByTimeAsync(TD_TRANSFER_RTN_TIMEOUT_MS)
    await w.setProps({ open: true })
    await nextTick()

    expect(w.find('[data-test="td-transfer-result"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-unconfirmed"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-waiting"]').exists()).toBe(false)
    expect((w.find('[data-test="td-transfer-bank-password"]').element as HTMLInputElement).value).toBe('')
    expect((w.find('[data-test="td-transfer-future-password"]').element as HTMLInputElement).value).toBe('')
  })

  it('切换账户不串数据：各账户独立条目、回填对应四项；切回原账户恢复原值', async () => {
    const w = mountDialog()
    // 账户 1 提交成功
    await fill(w, { bankAccount: '6222000000000001' })
    vi.useFakeTimers()
    await submitToWaiting(w, 42)
    notifyTdTransferRtn(transferRsp({ request_id: 42, error_id: 0, transfer_status: '0' }))
    await nextTick()
    await w.find('[data-test="td-transfer-close"]').trigger('click')
    await w.setProps({ open: false })
    await nextTick()

    // 切到账户 2：未提交过，表单回到默认值（不串账户 1 的银行信息）
    await w.setProps({ accountId: 'account_002' })
    await w.setProps({ open: true })
    await nextTick()
    expect((w.find('[data-test="td-transfer-bank-id"]').element as HTMLInputElement).value).toBe('')
    expect((w.find('[data-test="td-transfer-bank-account"]').element as HTMLInputElement).value).toBe('')
    expect((w.find('[data-test="td-transfer-currency"]').element as HTMLInputElement).value).toBe('CNY')
    expect(w.find('[data-test="td-transfer-cust-type-0"]').attributes('aria-pressed')).toBe('true')

    // 账户 2 提交另一组非敏感值
    await fill(w, {
      bankId: '2',
      bankAccount: '6222000000000002',
      currency: 'USD',
      custType: 1,
      amount: '250',
    })
    await submitToWaiting(w, 43)
    notifyTdTransferRtn(transferRsp({
      account_id: 'account_002', request_id: 43, error_id: 0, transfer_status: '0',
    }))
    await nextTick()
    await w.find('[data-test="td-transfer-close"]').trigger('click')
    await w.setProps({ open: false })
    await nextTick()

    const stored = JSON.parse(localStorage.getItem(STORAGE_KEY_USER1)!) as Record<string, unknown>
    expect(stored.account_001).toEqual({
      bank_id: '1',
      bank_account: '6222000000000001',
      currency_id: 'CNY',
      cust_type: 0,
    })
    expect(stored.account_002).toEqual({
      bank_id: '2',
      bank_account: '6222000000000002',
      currency_id: 'USD',
      cust_type: 1,
    })

    // 重开账户 2：回填账户 2 的值
    await w.setProps({ open: true })
    await nextTick()
    expect((w.find('[data-test="td-transfer-bank-id"]').element as HTMLInputElement).value).toBe('2')
    expect((w.find('[data-test="td-transfer-bank-account"]').element as HTMLInputElement).value)
      .toBe('6222000000000002')
    expect((w.find('[data-test="td-transfer-currency"]').element as HTMLInputElement).value).toBe('USD')
    expect(w.find('[data-test="td-transfer-cust-type-1"]').attributes('aria-pressed')).toBe('true')
    expect((w.find('[data-test="td-transfer-bank-password"]').element as HTMLInputElement).value).toBe('')

    // 开着弹窗切账户：重置并回填账户 1，不串账户 2
    await w.setProps({ accountId: 'account_001' })
    await nextTick()
    expect((w.find('[data-test="td-transfer-bank-id"]').element as HTMLInputElement).value).toBe('1')
    expect((w.find('[data-test="td-transfer-bank-account"]').element as HTMLInputElement).value)
      .toBe('6222000000000001')
    expect((w.find('[data-test="td-transfer-currency"]').element as HTMLInputElement).value).toBe('CNY')
    expect(w.find('[data-test="td-transfer-cust-type-0"]').attributes('aria-pressed')).toBe('true')
    expect((w.find('[data-test="td-transfer-amount"]').element as HTMLInputElement).value).toBe('')

    await w.setProps({ accountId: 'account_002' })
    await nextTick()
    expect((w.find('[data-test="td-transfer-bank-account"]').element as HTMLInputElement).value)
      .toBe('6222000000000002')
    expect(w.find('[data-test="td-transfer-cust-type-1"]').attributes('aria-pressed')).toBe('true')
  })

  it('用户隔离：换用户登录读不到上一用户的记忆，写入落到当前用户键', async () => {
    const w = mountDialog()
    await toWaiting(w, 42)
    notifyTdTransferRtn(transferRsp({ request_id: 42, error_id: 0, transfer_status: '0' }))
    await nextTick()
    await w.find('[data-test="td-transfer-close"]').trigger('click')
    await w.setProps({ open: false })
    w.unmount()
    wrapper = null

    loginAs(2)
    const w2 = mountDialog()
    // 用户 2 不读用户 1 的回填
    expect((w2.find('[data-test="td-transfer-bank-id"]').element as HTMLInputElement).value).toBe('')
    expect((w2.find('[data-test="td-transfer-bank-account"]').element as HTMLInputElement).value).toBe('')

    await fill(w2, { bankId: '9', bankAccount: '6222000000000009' })
    await submitToWaiting(w2, 43)
    notifyTdTransferRtn(transferRsp({
      account_id: 'account_001', request_id: 43, error_id: 0, transfer_status: '0',
    }))
    await nextTick()

    const keyUser2 = 'dztrader:td-transfer-bank:v1:2'
    expect(JSON.parse(localStorage.getItem(keyUser2)!)).toEqual({
      account_001: {
        bank_id: '9',
        bank_account: '6222000000000009',
        currency_id: 'CNY',
        cust_type: 0,
      },
    })
    expect(JSON.parse(localStorage.getItem(STORAGE_KEY_USER1)!)).toEqual({
      account_001: {
        bank_id: '1',
        bank_account: '6222020200112233',
        currency_id: 'CNY',
        cust_type: 0,
      },
    })
  })

  it('用户身份未知：回退无后缀键（不影响读写）', async () => {
    useAuthStore().user = null
    const w = mountDialog()
    await toWaiting(w, 42)
    const stored = localStorage.getItem('dztrader:td-transfer-bank:v1')
    expect(stored).not.toBeNull()
    expect(JSON.parse(stored!)).toHaveProperty('account_001')
    await w.find('[data-test="td-transfer-close"]').trigger('click')
    await w.setProps({ open: false })
    await w.setProps({ open: true })
    await nextTick()
    expect((w.find('[data-test="td-transfer-bank-id"]').element as HTMLInputElement).value).toBe('1')
  })
})

describe('TdAccountTransferDialog · 无障碍', () => {
  it('Modal: role=dialog / aria-modal / aria-labelledby 指向标题；Esc 关闭最上层', async () => {
    const w = mountDialog()
    await nextTick()
    const dialog = w.find('.ds-dialog')
    expect(dialog.exists()).toBe(true)
    expect(dialog.attributes('role')).toBe('dialog')
    expect(dialog.attributes('aria-modal')).toBe('true')
    const labelledby = dialog.attributes('aria-labelledby')
    expect(labelledby).toBeTruthy()
    const title = w.find(`[id="${labelledby}"]`)
    expect(title.exists()).toBe(true)
    expect(title.text()).toBe('交易账户出入金')

    document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape' }))
    await nextTick()
    expect(w.emitted('close')).toBeTruthy()
  })

  it('错误 role=alert；等待/成功/未确认 role=status', async () => {
    const w = mountDialog()
    await w.find('[data-test="td-transfer-next"]').trigger('click')
    expect(w.find('[data-test="td-transfer-error"]').attributes('role')).toBe('alert')

    await fill(w)
    await submitToWaiting(w, 42)
    expect(w.find('[data-test="td-transfer-waiting"]').attributes('role')).toBe('status')

    notifyTdTransferRtn(transferRsp({ request_id: 42, error_id: 0, transfer_status: '0' }))
    await nextTick()
    expect(w.find('[data-test="td-transfer-result"]').attributes('role')).toBe('status')
  })

  it('未确认态 role=status', async () => {
    const w = mountDialog()
    await fill(w)
    vi.useFakeTimers()
    await submitToWaiting(w, 42)
    await vi.advanceTimersByTimeAsync(TD_TRANSFER_RTN_TIMEOUT_MS)
    await nextTick()
    expect(w.find('[data-test="td-transfer-unconfirmed"]').attributes('role')).toBe('status')
  })
})

// #933：顶部切换扩为三项「入金 / 出金 / 当日流水」；当日流水为只读面板（纯 REST、不注册新 WS），
// 不出现入金/出金表单与提交/取消按钮，切回保留表单状态，关闭重开回到默认入金。
describe('TdAccountTransferDialog · 当日流水 tab（#933）', () => {
  function serialRow(overrides: Partial<TdTransferSerialRow> = {}): TdTransferSerialRow {
    return {
      account_id: 'account_001',
      date: '20261217',
      time: 34200,
      direction: 'in',
      amount: 1000,
      status: 'valid',
      ext: {
        trade_code: '202001',
        bank_account: '6222020200112233',
        plate_serial: 1001,
        bank_serial: 'B-1001',
        future_serial: 2002,
        error_msg: '',
      },
      ...overrides,
    }
  }

  function transfersResponse(
    items: TdTransferSerialRow[],
    overrides: Partial<TdTransfersResponse> = {},
  ): TdTransfersResponse {
    return {
      available: true,
      trading_day: '20261217',
      online_accounts: ['account_001'],
      items,
      next_cursor: null,
      ...overrides,
    } as TdTransfersResponse
  }

  it('三项切换：默认入金；切到当日流水加载流水、不调用 submitTransfer、不显示表单与提交/取消按钮', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValue(transfersResponse([serialRow()]))
    const w = mountDialog()

    const inBtn = w.find('[data-test="td-transfer-direction-in"]')
    const outBtn = w.find('[data-test="td-transfer-direction-out"]')
    const serialsBtn = w.find('[data-test="td-transfer-tab-serials"]')
    expect(inBtn.attributes('aria-pressed')).toBe('true')
    expect(outBtn.attributes('aria-pressed')).toBe('false')
    expect(serialsBtn.attributes('aria-pressed')).toBe('false')
    expect(serialsBtn.classes()).toContain('ds-btn--secondary')
    expect(tdApi.getTransfers).not.toHaveBeenCalled()

    await serialsBtn.trigger('click')
    await flushPromises()

    expect(serialsBtn.attributes('aria-pressed')).toBe('true')
    expect(serialsBtn.classes()).toContain('ds-btn--primary')
    expect(inBtn.attributes('aria-pressed')).toBe('false')
    expect(outBtn.attributes('aria-pressed')).toBe('false')
    // 只带 accounts:[accountId]；缺省 date 由服务端解释为当前交易日
    expect(tdApi.getTransfers).toHaveBeenCalledTimes(1)
    expect(tdApi.getTransfers).toHaveBeenCalledWith({ accounts: ['account_001'] })
    expect(vi.mocked(tdApi.getTransfers).mock.calls[0][0]).not.toHaveProperty('date')
    expect(tdApi.submitTransfer).not.toHaveBeenCalled()

    // 流水面板可见；入金/出金表单与 footer 提交/取消逻辑隐藏，仅保留关闭
    expect(w.find('[data-test="td-transfer-serials"]').exists()).toBe(true)
    expect(w.findAll('[data-test="td-transfer-serial-row"]')).toHaveLength(1)
    expect(w.find('[data-test="td-transfer-amount"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-direction-hint"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-next"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-cancel"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-submit"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-close"]').exists()).toBe(true)
  })

  it('切回入金/出金：保留表单状态与提示；既有出金提交与等待态行为不回归', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValue(transfersResponse([]))
    const w = mountDialog()
    await fill(w, { toConfirm: false, amount: '88.5', bankAccount: '6222000000000009' })

    await w.find('[data-test="td-transfer-tab-serials"]').trigger('click')
    await flushPromises()
    expect(w.find('[data-test="td-transfer-serials"]').exists()).toBe(true)
    expect(w.find('[data-test="td-transfer-amount"]').exists()).toBe(false)

    // 直接点「出金」：切回表单并保留已填值
    await w.find('[data-test="td-transfer-direction-out"]').trigger('click')
    expect(w.find('[data-test="td-transfer-direction-out"]').attributes('aria-pressed')).toBe('true')
    expect(w.find('[data-test="td-transfer-tab-serials"]').attributes('aria-pressed')).toBe('false')
    expect(w.find('[data-test="td-transfer-serials"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-direction-hint"]').text()).toContain('202002')
    expect((w.find('[data-test="td-transfer-amount"]').element as HTMLInputElement).value).toBe('88.5')
    expect((w.find('[data-test="td-transfer-bank-account"]').element as HTMLInputElement).value)
      .toBe('6222000000000009')

    // 既有提交流程照常工作（确认 → 提交 → 等待态）
    await w.find('[data-test="td-transfer-next"]').trigger('click')
    await nextTick()
    expect(w.find('[data-test="td-transfer-confirm-summary"]').text()).toContain('出金')
    vi.mocked(tdApi.submitTransfer).mockResolvedValue({ ok: true, request_id: 42 })
    await w.find('[data-test="td-transfer-submit"]').trigger('click')
    await flushPromises()
    expect(tdApi.submitTransfer).toHaveBeenCalledTimes(1)
    expect(tdApi.submitTransfer).toHaveBeenCalledWith('account_001', expect.objectContaining({
      direction: 'out',
      amount: 88.5,
      bank_account: '6222000000000009',
    }))
    expect(w.find('[data-test="td-transfer-waiting"]').exists()).toBe(true)
  })

  it('降级集成：available:false 展示降级文案、不显示行、不当作空；仍可关闭并回到默认入金', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValue({ available: false, reason: 'schema_mismatch' })
    const w = mountDialog()
    await w.find('[data-test="td-transfer-tab-serials"]').trigger('click')
    await flushPromises()

    const degraded = w.find('[data-test="td-transfer-serials-degraded"]')
    expect(degraded.exists()).toBe(true)
    expect(degraded.text()).toContain('交易库版本与当前程序不符')
    expect(w.find('[data-test="td-transfer-serials-empty"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-serials-error"]').exists()).toBe(false)
    expect(w.find('[data-test="td-transfer-serial-row"]').exists()).toBe(false)

    await w.find('[data-test="td-transfer-close"]').trigger('click')
    expect(w.emitted('close')).toBeTruthy()
    expect(tdApi.submitTransfer).not.toHaveBeenCalled()
  })

  it('关闭并重新打开：回到默认入金（表单可见、流水卸载），再次切到当日流水会重新加载', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValue(transfersResponse([serialRow()]))
    const w = mountDialog()
    await w.find('[data-test="td-transfer-tab-serials"]').trigger('click')
    await flushPromises()
    expect(tdApi.getTransfers).toHaveBeenCalledTimes(1)

    await w.find('[data-test="td-transfer-close"]').trigger('click')
    await w.setProps({ open: false })
    await nextTick()
    await w.setProps({ open: true })
    await nextTick()

    expect(w.find('[data-test="td-transfer-direction-in"]').attributes('aria-pressed')).toBe('true')
    expect(w.find('[data-test="td-transfer-tab-serials"]').attributes('aria-pressed')).toBe('false')
    expect(w.find('[data-test="td-transfer-amount"]').exists()).toBe(true)
    expect(w.find('[data-test="td-transfer-serials"]').exists()).toBe(false)
    expect(tdApi.getTransfers).toHaveBeenCalledTimes(1)

    await w.find('[data-test="td-transfer-tab-serials"]').trigger('click')
    await flushPromises()
    expect(tdApi.getTransfers).toHaveBeenCalledTimes(2)
    expect(tdApi.getTransfers).toHaveBeenLastCalledWith({ accounts: ['account_001'] })
  })

  it('从当日流水切到出金再切回当日流水：再次挂载触发新的加载（表单值仍保留）', async () => {
    vi.mocked(tdApi.getTransfers).mockResolvedValue(transfersResponse([]))
    const w = mountDialog()
    await fill(w, { toConfirm: false, amount: '66' })
    await w.find('[data-test="td-transfer-tab-serials"]').trigger('click')
    await flushPromises()
    await w.find('[data-test="td-transfer-direction-in"]').trigger('click')
    expect(w.find('[data-test="td-transfer-serials"]').exists()).toBe(false)
    expect((w.find('[data-test="td-transfer-amount"]').element as HTMLInputElement).value).toBe('66')
    await w.find('[data-test="td-transfer-tab-serials"]').trigger('click')
    await flushPromises()
    expect(tdApi.getTransfers).toHaveBeenCalledTimes(2)
  })
})
