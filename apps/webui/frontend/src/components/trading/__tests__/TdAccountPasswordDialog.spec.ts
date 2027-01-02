import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { DOMWrapper, mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import TdAccountPasswordDialog from '../TdAccountPasswordDialog.vue'
import { tdApi } from '@/api/td'
import { ApiError, ApiTimeoutError } from '@/api/client'
import { resetOverlayStackForTest } from '@/composables/overlayStack'
import {
  notifyTdPasswordUpdate,
  resetTdPasswordUpdateForTest,
  TD_PASSWORD_UPDATE_TIMEOUT_MS,
} from '@/composables/tdPasswordUpdate'
import type { TdPasswordType, TdPasswordUpdateRsp } from '@/types/api'

// 交易账户改密弹窗（#931；契约 rest §2.9.18 / 契约 webui-ws §5 第 21 条）。
// 覆盖：类型切换、字段语义与 label 配对、不套用 12 位策略、二次确认与影响提示、
// 提交中禁用、成功清空 + 常驻结果、失败 error_msg 优先与错误码兜底、REST 预检映射、
// 10s 未确认不自动重试、HTTP 超时只说未确认、WS request_id/account_id 关联与幂等、
// 早到响应、notify_ui 不清 pending、敏感值不落存储/console/DOM。

vi.mock('@/api/td', () => ({
  tdApi: { changeAccountPassword: vi.fn() },
}))

let wrapper: VueWrapper | null = null

function mountDialog(overrides: Partial<{
  open: boolean
  accountId: string
  accountName: string
}> = {}) {
  wrapper = mount(TdAccountPasswordDialog, {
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

/** Modal 已 Teleport 到 body（#1119）：对话框内元素不在 wrapper 内，统一从 document.body 查 */
const bodyDom = () => new DOMWrapper(document.body)

function passwordRsp(overrides: Partial<TdPasswordUpdateRsp> = {}): TdPasswordUpdateRsp {
  return {
    account_id: 'account_001',
    password_type: 'U',
    error_id: 0,
    error_msg: '',
    time: 0,
    request_id: 42,
    ...overrides,
  }
}

interface FillOptions {
  type?: TdPasswordType
  old?: string
  next?: string
  confirm?: string
  currency?: string
  toConfirm?: boolean
}

async function fill(
  options: FillOptions = {},
): Promise<void> {
  const type = options.type ?? 'U'
  if (type === 'A') {
    await bodyDom().find('[data-test="td-password-type-A"]').trigger('click')
  }
  await bodyDom().find('[data-test="td-password-old"]').setValue(options.old ?? 'OldPass!9')
  await bodyDom().find('[data-test="td-password-new"]').setValue(options.next ?? 'NewPass!8')
  await bodyDom().find('[data-test="td-password-confirm"]')
    .setValue(options.confirm ?? options.next ?? 'NewPass!8')
  if (options.currency !== undefined) {
    await bodyDom().find('[data-test="td-password-currency"]').setValue(options.currency)
  }
  if (options.toConfirm !== false) {
    await bodyDom().find('[data-test="td-password-next"]').trigger('click')
    await nextTick()
  }
}

async function toWaiting(
  requestId = 42,
): Promise<void> {
  vi.mocked(tdApi.changeAccountPassword).mockResolvedValue({ ok: true, request_id: requestId })
  await fill()
  await bodyDom().find('[data-test="td-password-submit"]').trigger('click')
  await flushPromises()
  expect(bodyDom().find('[data-test="td-password-waiting"]').exists()).toBe(true)
}

beforeEach(() => {
  vi.resetAllMocks()
  resetTdPasswordUpdateForTest()
  resetOverlayStackForTest()
  localStorage.clear()
  sessionStorage.clear()
})

afterEach(() => {
  vi.useRealTimers()
  wrapper?.unmount()
  wrapper = null
  // 用例结束确认 Teleport 到 body 的弹窗无残留并兜底清理，避免跨用例 DOM 泄漏（#1119）
  const leaked = document.body.querySelector('[role="dialog"]')
  document.body.innerHTML = ''
  document.body.style.overflow = ''
  resetTdPasswordUpdateForTest()
  resetOverlayStackForTest()
  expect(leaked, '用例结束时 body 留有残留对话框').toBeNull()
})

describe('TdAccountPasswordDialog · 表单语义与基本校验', () => {
  it('打开默认交易登录密码；字段 type=password 与 autocomplete；label↔input 经 useFieldId 唯一配对', () => {
    mountDialog()

    expect(bodyDom().text()).toContain('修改交易账户密码')
    expect(bodyDom().find('[data-test="td-password-account"]').text()).toContain('主账户')
    expect(bodyDom().find('[data-test="td-password-type-U"]').attributes('aria-pressed')).toBe('true')
    expect(bodyDom().find('[data-test="td-password-type-A"]').attributes('aria-pressed')).toBe('false')
    // #1378：密码类型组迁到共享 SegmentedControl（role=group + .ds-segmented__item）
    const typeGroup = bodyDom().find('[role="group"][aria-label="密码类型"]')
    expect(typeGroup.exists(), '密码类型组缺少 role=group + aria-label').toBe(true)
    expect(typeGroup.findAll('.ds-segmented__item')).toHaveLength(2)
    expect(bodyDom().find('[data-test="td-password-currency"]').exists()).toBe(false)

    const oldInput = bodyDom().find('[data-test="td-password-old"]')
    const newInput = bodyDom().find('[data-test="td-password-new"]')
    const confirmInput = bodyDom().find('[data-test="td-password-confirm"]')
    for (const input of [oldInput, newInput, confirmInput]) {
      expect(input.attributes('type')).toBe('password')
    }
    expect(oldInput.attributes('autocomplete')).toBe('current-password')
    expect(newInput.attributes('autocomplete')).toBe('new-password')
    expect(confirmInput.attributes('autocomplete')).toBe('new-password')

    const labels = bodyDom().findAll('label')
    expect(labels).toHaveLength(3)
    const ids: string[] = []
    for (const label of labels) {
      const forId = label.attributes('for')
      expect(forId, 'label 缺少 for').toBeTruthy()
      ids.push(forId!)
      const target = bodyDom().find(`[id="${forId}"]`)
      expect(target.exists(), `label for=${forId} 未关联控件`).toBe(true)
      expect(target.element.tagName).toBe('INPUT')
    }
    expect(new Set(ids).size).toBe(3)
  })

  it('切换到资金密码：显示币种（默认 CNY、可编辑）；切回交易登录密码隐藏币种', async () => {
    mountDialog()
    await bodyDom().find('[data-test="td-password-type-A"]').trigger('click')

    expect(bodyDom().find('[data-test="td-password-type-A"]').attributes('aria-pressed')).toBe('true')
    expect(bodyDom().find('[data-test="td-password-type-U"]').attributes('aria-pressed')).toBe('false')
    const currency = bodyDom().find('[data-test="td-password-currency"]')
    expect(currency.exists()).toBe(true)
    expect((currency.element as HTMLInputElement).value).toBe('CNY')
    expect(bodyDom().find('[data-test="td-password-type-hint"]').text()).toContain('资金密码')
    // 币种 label 也用 useFieldId 配对
    const label = bodyDom().findAll('label').find(el => el.text() === '币种')
    expect(label?.attributes('for')).toBe(currency.attributes('id'))

    await currency.setValue('USD')
    expect((currency.element as HTMLInputElement).value).toBe('USD')

    await bodyDom().find('[data-test="td-password-type-U"]').trigger('click')
    expect(bodyDom().find('[data-test="td-password-currency"]').exists()).toBe(false)
  })

  it('基本校验：空旧密码/空新密码/两次不一致在「下一步」本地拦下，不发请求', async () => {
    mountDialog()

    await bodyDom().find('[data-test="td-password-next"]').trigger('click')
    expect(bodyDom().find('[data-test="td-password-error"]').attributes('role')).toBe('alert')
    expect(bodyDom().find('[data-test="td-password-error"]').text()).toContain('请输入旧密码')
    expect(bodyDom().find('[data-test="td-password-submit"]').exists()).toBe(false)

    await fill({ old: 'OldPass!9', next: '', confirm: '', toConfirm: false })
    await bodyDom().find('[data-test="td-password-next"]').trigger('click')
    expect(bodyDom().find('[data-test="td-password-error"]').text()).toContain('请输入新密码')

    await fill({
      old: 'OldPass!9', next: 'NewPass!8', confirm: 'OtherPass!7', toConfirm: false,
    })
    await bodyDom().find('[data-test="td-password-next"]').trigger('click')
    expect(bodyDom().find('[data-test="td-password-error"]').text()).toContain('两次输入的新密码不一致')
    expect(tdApi.changeAccountPassword).not.toHaveBeenCalled()
  })

  it('不套用 12 位密码策略：短新密码可通过校验进入确认步骤（仍要求非空与两次一致）', async () => {
    mountDialog()
    await fill({ old: 'old', next: 'ab', confirm: 'ab' })

    expect(bodyDom().find('[data-test="td-password-confirm-summary"]').exists()).toBe(true)
    expect(bodyDom().text()).not.toContain('12 位')
    expect(bodyDom().text()).not.toContain('密码长度')
    expect(tdApi.changeAccountPassword).not.toHaveBeenCalled()
  })

  it('协议字节上限（40/3 字节）仍在本地拦截；不是强度策略', async () => {
    mountDialog()
    await fill({ old: 'old', next: 'a'.repeat(41), confirm: 'a'.repeat(41), toConfirm: false })
    await bodyDom().find('[data-test="td-password-next"]').trigger('click')
    expect(bodyDom().find('[data-test="td-password-error"]').text()).toContain('新密码不能超过 40 字节')

    await fill({ type: 'A', old: 'old', next: 'new', confirm: 'new', currency: '', toConfirm: false })
    await bodyDom().find('[data-test="td-password-next"]').trigger('click')
    expect(bodyDom().find('[data-test="td-password-error"]').text()).toContain('请输入资金密码币种')

    await fill({ type: 'A', old: 'old', next: 'new', confirm: 'new', currency: 'USDD', toConfirm: false })
    await bodyDom().find('[data-test="td-password-next"]').trigger('click')
    expect(bodyDom().find('[data-test="td-password-error"]').text()).toContain('币种不能超过 3 字节')
    expect(tdApi.changeAccountPassword).not.toHaveBeenCalled()
  })
})

describe('TdAccountPasswordDialog · 二次确认与提交', () => {
  it('确认步骤展示影响提示与摘要（不含密码值）；确认前不发请求；U 提交不带 currency_id', async () => {
    mountDialog()
    await fill({ type: 'U', old: 'OldPass!9', next: 'NewPass!8' })

    expect(bodyDom().find('[data-test="td-password-confirm-summary"]').text()).toContain('交易登录密码')
    const impact = bodyDom().find('[data-test="td-password-confirm-impact"]')
    expect(impact.attributes('role')).toBe('status')
    expect(impact.text()).toContain('当前登录会话保持在线')
    expect(impact.text()).toContain('下次登录或断线重连')
    expect(bodyDom().text()).not.toContain('OldPass!9')
    expect(bodyDom().text()).not.toContain('NewPass!8')
    expect(tdApi.changeAccountPassword).not.toHaveBeenCalled()

    vi.mocked(tdApi.changeAccountPassword).mockResolvedValue({ ok: true, request_id: 42 })
    await bodyDom().find('[data-test="td-password-submit"]').trigger('click')
    await flushPromises()

    expect(tdApi.changeAccountPassword).toHaveBeenCalledTimes(1)
    expect(tdApi.changeAccountPassword).toHaveBeenCalledWith('account_001', {
      password_type: 'U',
      old_password: 'OldPass!9',
      new_password: 'NewPass!8',
    })
    const body = vi.mocked(tdApi.changeAccountPassword).mock.calls[0][1]
    expect(body).not.toHaveProperty('currency_id')
    expect(bodyDom().find('[data-test="td-password-waiting"]').attributes('role')).toBe('status')
  })

  it('A 默认币种 CNY 随请求传递；确认页展示币种与不影响登录会话的提示', async () => {
    mountDialog()
    await fill({ type: 'A', old: 'OldPass!9', next: 'NewPass!8' })
    expect(bodyDom().find('[data-test="td-password-confirm-summary"]').text()).toContain('资金密码')
    expect(bodyDom().find('[data-test="td-password-confirm-summary"]').text()).toContain('CNY')
    expect(bodyDom().find('[data-test="td-password-confirm-impact"]').text()).toContain('不影响当前登录会话')
    expect(bodyDom().find('[data-test="td-password-confirm-impact"]').text()).toContain('出入金验证')
    vi.mocked(tdApi.changeAccountPassword).mockResolvedValue({ ok: true, request_id: 51 })
    await bodyDom().find('[data-test="td-password-submit"]').trigger('click')
    await flushPromises()
    expect(tdApi.changeAccountPassword).toHaveBeenCalledWith('account_001', {
      password_type: 'A',
      old_password: 'OldPass!9',
      new_password: 'NewPass!8',
      currency_id: 'CNY',
    })
  })

  it('A 币种可编辑：修改为 USD 后确认页与请求体均使用 USD', async () => {
    mountDialog()
    await fill({ type: 'A', old: 'OldPass!9', next: 'NewPass!8', currency: 'USD' })
    expect(bodyDom().find('[data-test="td-password-confirm-summary"]').text()).toContain('USD')
    vi.mocked(tdApi.changeAccountPassword).mockResolvedValue({ ok: true, request_id: 52 })
    await bodyDom().find('[data-test="td-password-submit"]').trigger('click')
    await flushPromises()
    expect(tdApi.changeAccountPassword).toHaveBeenCalledWith('account_001', {
      password_type: 'A',
      old_password: 'OldPass!9',
      new_password: 'NewPass!8',
      currency_id: 'USD',
    })
  })

  it('提交中禁用防重入：按钮禁用、重复点击不二次请求、连点/关闭被忽略', async () => {
    let resolveRequest: (value: { ok: boolean; request_id: number }) => void = () => {}
    vi.mocked(tdApi.changeAccountPassword).mockImplementation(() => new Promise((resolve) => {
      resolveRequest = resolve
    }))
    const w = mountDialog()
    await fill()

    await bodyDom().find('[data-test="td-password-submit"]').trigger('click')
    expect(bodyDom().find('[data-test="td-password-submit"]').attributes('disabled')).toBeDefined()
    expect(bodyDom().find('[data-test="td-password-submit"]').text()).toContain('提交中')
    expect(bodyDom().find('[data-test="td-password-back"]').attributes('disabled')).toBeDefined()

    await bodyDom().find('[data-test="td-password-submit"]').trigger('click')
    await bodyDom().find('.ds-dialog__close').trigger('click')
    expect(tdApi.changeAccountPassword).toHaveBeenCalledTimes(1)
    expect(w.emitted('close')).toBeUndefined()

    resolveRequest({ ok: true, request_id: 42 })
    await flushPromises()
    expect(bodyDom().find('[data-test="td-password-waiting"]').exists()).toBe(true)
  })
})

describe('TdAccountPasswordDialog · 成功/失败/未确认与敏感字段', () => {
  it('成功：清空敏感字段、显示常驻结果（role=status），影响提示按类型区分；无本地存储/console/DOM 泄漏', async () => {
    const secrets = ['OldPass!9', 'NewPass!8']
    const consoleSpies = [
      vi.spyOn(console, 'log'),
      vi.spyOn(console, 'warn'),
      vi.spyOn(console, 'error'),
      vi.spyOn(console, 'info'),
    ]
    try {
      const w = mountDialog()
      await toWaiting(42)

      notifyTdPasswordUpdate(passwordRsp({ request_id: 42, error_id: 0 }))
      await nextTick()

      const result = bodyDom().find('[data-test="td-password-result"]')
      expect(result.exists()).toBe(true)
      expect(result.attributes('role')).toBe('status')
      expect(result.text()).toContain('当前会话保持在线')
      expect(result.text()).toContain('下次登录或断线重连')
      expect(result.text()).toContain('新密码')
      // 表单不再渲染，敏感字段已清空
      expect(bodyDom().findAll('input').length).toBe(0)
      expect(bodyDom().text()).not.toContain(secrets[0])
      expect(bodyDom().text()).not.toContain(secrets[1])
      expect(localStorage.length).toBe(0)
      expect(sessionStorage.length).toBe(0)
      for (const spy of consoleSpies) {
        for (const call of spy.mock.calls) {
          expect(JSON.stringify(call)).not.toContain(secrets[0])
          expect(JSON.stringify(call)).not.toContain(secrets[1])
        }
      }
      // 关闭再打开：回到干净表单（敏感值与结果都不残留）
      await bodyDom().find('[data-test="td-password-close"]').trigger('click')
      expect(w.emitted('close')).toBeTruthy()
      await w.setProps({ open: false })
      await w.setProps({ open: true })
      await nextTick()
      expect(bodyDom().find('[data-test="td-password-result"]').exists()).toBe(false)
      expect((bodyDom().find('[data-test="td-password-old"]').element as HTMLInputElement).value).toBe('')
      expect((bodyDom().find('[data-test="td-password-new"]').element as HTMLInputElement).value).toBe('')
      expect((bodyDom().find('[data-test="td-password-confirm"]').element as HTMLInputElement).value).toBe('')
    } finally {
      for (const spy of consoleSpies) spy.mockRestore()
    }
  })

  it('资金密码（A）成功提示不影响登录会话、用于后续出入金验证', async () => {
    mountDialog()
    vi.mocked(tdApi.changeAccountPassword).mockResolvedValue({ ok: true, request_id: 51 })
    await fill({ type: 'A', old: 'OldPass!9', next: 'NewPass!8' })
    await bodyDom().find('[data-test="td-password-submit"]').trigger('click')
    await flushPromises()

    notifyTdPasswordUpdate(passwordRsp({ password_type: 'A', request_id: 51 }))
    await nextTick()

    const result = bodyDom().find('[data-test="td-password-result"]')
    expect(result.attributes('role')).toBe('status')
    expect(result.text()).toContain('不影响当前登录会话')
    expect(result.text()).toContain('出入金验证')
    expect(result.text()).not.toContain('保持在线')
  })

  it('失败：error_msg 非空优先展示（role=alert）', async () => {
    mountDialog()
    await toWaiting(42)
    notifyTdPasswordUpdate(passwordRsp({
      request_id: 42, error_id: 3, error_msg: 'CTP:原密码错误',
    }))
    await nextTick()

    const error = bodyDom().find('[data-test="td-password-error"]')
    expect(error.attributes('role')).toBe('alert')
    expect(error.text()).toBe('CTP:原密码错误')
    expect(bodyDom().find('[data-test="td-password-result"]').exists()).toBe(false)
    expect(bodyDom().findAll('input').length).toBe(0)
  })

  it('失败：error_msg 为空时用带错误码的中文兜底', async () => {
    mountDialog()
    await toWaiting(43)
    notifyTdPasswordUpdate(passwordRsp({ request_id: 43, error_id: 1, error_msg: '' }))
    await nextTick()
    const error = bodyDom().find('[data-test="td-password-error"]')
    expect(error.text()).toBe('修改失败（错误码 1）')
  })

  it('失败 error_msg 若回显了本次提交的密码值：不得展示，回落错误码兜底', async () => {
    mountDialog()
    await toWaiting(42)
    notifyTdPasswordUpdate(passwordRsp({
      request_id: 42, error_id: 2, error_msg: 'rejected OldPass!9 and NewPass!8',
    }))
    await nextTick()

    const error = bodyDom().find('[data-test="td-password-error"]')
    expect(error.text()).toBe('修改失败（错误码 2）')
    expect(bodyDom().text()).not.toContain('OldPass!9')
    expect(bodyDom().text()).not.toContain('NewPass!8')
  })

  const REST_ERROR_CASES: ReadonlyArray<{
    status: number
    body: { error: string; code?: string }
    expected: string
  }> = [
    { status: 403, body: { error: 'admin required', code: 'admin_required' }, expected: '管理员' },
    { status: 404, body: { error: 'account not found', code: 'account_not_found' }, expected: '不存在' },
    { status: 409, body: { error: 'td gateway not running', code: 'gateway_not_running' }, expected: '未运行' },
    { status: 409, body: { error: 'account offline', code: 'account_offline' }, expected: '未就绪' },
    { status: 503, body: { error: 'shm writer not available' }, expected: '暂不可用' },
    { status: 400, body: { error: 'bad request' }, expected: '不合法' },
    { status: 401, body: { error: 'unauthorized' }, expected: '登录已失效' },
  ]

  it.each(REST_ERROR_CASES)('REST 预检失败 $status（$expected）：映射中文原因、不回显英文 error 或机器码', async ({ status, body, expected }) => {
    vi.mocked(tdApi.changeAccountPassword).mockRejectedValue(new ApiError(status, body))
    mountDialog()
    await fill()
    await bodyDom().find('[data-test="td-password-submit"]').trigger('click')
    await flushPromises()

    const error = bodyDom().find('[data-test="td-password-error"]')
    expect(error.exists()).toBe(true)
    expect(error.attributes('role')).toBe('alert')
    expect(error.text()).toContain(expected)
    expect(error.text()).not.toContain(body.error)
    if (body.code !== undefined) expect(error.text()).not.toContain(body.code)
    // 确定失败（保证未写帧）：退回表单，可修正后重试
    expect(bodyDom().find('[data-test="td-password-next"]').exists()).toBe(true)
    expect(tdApi.changeAccountPassword).toHaveBeenCalledTimes(1)
  })

  it('网络层失败（无响应）：中文网络提示，不回显底层英文', async () => {
    vi.mocked(tdApi.changeAccountPassword).mockRejectedValue(new Error('Failed to fetch'))
    mountDialog()
    await fill()
    await bodyDom().find('[data-test="td-password-submit"]').trigger('click')
    await flushPromises()

    const error = bodyDom().find('[data-test="td-password-error"]')
    expect(error.text()).toContain('无法连接服务器')
    expect(error.text()).not.toContain('Failed to fetch')
  })

  it('HTTP 超时（ApiTimeoutError）：只显示结果未确认、不判失败、不自动重试', async () => {
    vi.mocked(tdApi.changeAccountPassword).mockRejectedValue(new ApiTimeoutError(10_000))
    const w = mountDialog()
    await fill()
    await bodyDom().find('[data-test="td-password-submit"]').trigger('click')
    await flushPromises()

    const unconfirmed = bodyDom().find('[data-test="td-password-unconfirmed"]')
    expect(unconfirmed.exists()).toBe(true)
    expect(unconfirmed.attributes('role')).toBe('status')
    expect(unconfirmed.text()).toContain('未确认')
    expect(unconfirmed.text()).not.toContain('失败')
    expect(bodyDom().find('[data-test="td-password-submit"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="td-password-next"]').exists()).toBe(false)
    expect(tdApi.changeAccountPassword).toHaveBeenCalledTimes(1)
    expect(w.emitted('close')).toBeUndefined()
  })
})

describe('TdAccountPasswordDialog · WS 关联与超时', () => {
  it('10 秒未收到结果：只显示未确认、不自动重试不自动关闭；迟到匹配结果可更新终态一次，重复幂等', async () => {
    const w = mountDialog()
    await fill()
    vi.useFakeTimers()
    vi.mocked(tdApi.changeAccountPassword).mockResolvedValue({ ok: true, request_id: 42 })
    await bodyDom().find('[data-test="td-password-submit"]').trigger('click')
    await flushPromises()
    expect(bodyDom().find('[data-test="td-password-waiting"]').exists()).toBe(true)

    await vi.advanceTimersByTimeAsync(TD_PASSWORD_UPDATE_TIMEOUT_MS - 1)
    await nextTick()
    expect(bodyDom().find('[data-test="td-password-waiting"]').exists()).toBe(true)
    expect(bodyDom().find('[data-test="td-password-unconfirmed"]').exists()).toBe(false)

    await vi.advanceTimersByTimeAsync(1)
    await nextTick()
    const unconfirmed = bodyDom().find('[data-test="td-password-unconfirmed"]')
    expect(unconfirmed.exists()).toBe(true)
    expect(unconfirmed.attributes('role')).toBe('status')
    expect(unconfirmed.text()).toContain('结果未确认')
    expect(unconfirmed.text()).toContain('不会自动重试')
    expect(bodyDom().find('.ds-dialog').exists()).toBe(true)
    expect(w.emitted('close')).toBeUndefined()
    expect(tdApi.changeAccountPassword).toHaveBeenCalledTimes(1)

    // 未确认后迟到的匹配结果仍可更新终态一次
    notifyTdPasswordUpdate(passwordRsp({ request_id: 42, error_id: 0 }))
    await nextTick()
    expect(bodyDom().find('[data-test="td-password-result"]').exists()).toBe(true)
    expect(bodyDom().find('[data-test="td-password-unconfirmed"]').exists()).toBe(false)
    // 重复/迟到结果幂等：不重复改终态，也不再触发请求
    notifyTdPasswordUpdate(passwordRsp({ request_id: 42, error_id: 3, error_msg: 'late failure' }))
    await nextTick()
    expect(bodyDom().find('[data-test="td-password-result"]').exists()).toBe(true)
    expect(bodyDom().find('[data-test="td-password-error"]').exists()).toBe(false)
    expect(tdApi.changeAccountPassword).toHaveBeenCalledTimes(1)
  })

  it('只认同一 account_id + 同 request_id：错账户/错编号/request_id=0 不改状态，匹配才收口', async () => {
    mountDialog()
    await fill()
    vi.useFakeTimers()
    vi.mocked(tdApi.changeAccountPassword).mockResolvedValue({ ok: true, request_id: 42 })
    await bodyDom().find('[data-test="td-password-submit"]').trigger('click')
    await flushPromises()

    notifyTdPasswordUpdate(passwordRsp({ request_id: 42, account_id: 'account_999' }))
    notifyTdPasswordUpdate(passwordRsp({ request_id: 43, account_id: 'account_001' }))
    notifyTdPasswordUpdate(passwordRsp({ request_id: 0, account_id: 'account_001' }))
    await nextTick()

    expect(bodyDom().find('[data-test="td-password-waiting"]').exists()).toBe(true)
    expect(bodyDom().find('[data-test="td-password-result"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="td-password-error"]').exists()).toBe(false)

    // 同 account_id + 同 request_id 的结果才被认领
    notifyTdPasswordUpdate(passwordRsp({ request_id: 42, account_id: 'account_001', error_id: 0 }))
    await nextTick()
    expect(bodyDom().find('[data-test="td-password-result"]').exists()).toBe(true)
    expect(bodyDom().find('[data-test="td-password-waiting"]').exists()).toBe(false)
  })

  it('错配结果不解除超时：10 秒后仍进入未确认', async () => {
    mountDialog()
    await fill()
    vi.useFakeTimers()
    vi.mocked(tdApi.changeAccountPassword).mockResolvedValue({ ok: true, request_id: 42 })
    await bodyDom().find('[data-test="td-password-submit"]').trigger('click')
    await flushPromises()

    notifyTdPasswordUpdate(passwordRsp({ request_id: 43 }))
    notifyTdPasswordUpdate(passwordRsp({ request_id: 0 }))
    notifyTdPasswordUpdate(passwordRsp({ account_id: 'account_999', request_id: 42 }))
    await nextTick()
    expect(bodyDom().find('[data-test="td-password-waiting"]').exists()).toBe(true)

    await vi.advanceTimersByTimeAsync(TD_PASSWORD_UPDATE_TIMEOUT_MS)
    await nextTick()
    expect(bodyDom().find('[data-test="td-password-unconfirmed"]').exists()).toBe(true)
  })

  it('WS 结果先于 HTTP 响应到达：不白等 10 秒，HTTP 返回后立即收口为终态', async () => {
    let resolveRequest: (value: { ok: boolean; request_id: number }) => void = () => {}
    vi.mocked(tdApi.changeAccountPassword).mockImplementation(() => new Promise((resolve) => {
      resolveRequest = resolve
    }))
    mountDialog()
    await fill()
    vi.useFakeTimers()
    await bodyDom().find('[data-test="td-password-submit"]').trigger('click')

    // HTTP 尚未返回：结果先到，暂存不直接改终态
    notifyTdPasswordUpdate(passwordRsp({ request_id: 77, error_id: 0 }))
    await nextTick()
    expect(bodyDom().find('[data-test="td-password-result"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="td-password-submit"]').attributes('disabled')).toBeDefined()

    resolveRequest({ ok: true, request_id: 77 })
    await flushPromises()
    await nextTick()
    expect(bodyDom().find('[data-test="td-password-result"]').exists()).toBe(true)
    expect(bodyDom().find('[data-test="td-password-waiting"]').exists()).toBe(false)

    await vi.advanceTimersByTimeAsync(TD_PASSWORD_UPDATE_TIMEOUT_MS)
    await nextTick()
    expect(bodyDom().find('[data-test="td-password-unconfirmed"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="td-password-result"]').exists()).toBe(true)
  })

  it('早到结果属于别的 request_id：HTTP 返回后不认领，仍进入等待并按超时收口', async () => {
    let resolveRequest: (value: { ok: boolean; request_id: number }) => void = () => {}
    vi.mocked(tdApi.changeAccountPassword).mockImplementation(() => new Promise((resolve) => {
      resolveRequest = resolve
    }))
    mountDialog()
    await fill()
    vi.useFakeTimers()
    await bodyDom().find('[data-test="td-password-submit"]').trigger('click')
    notifyTdPasswordUpdate(passwordRsp({ request_id: 77, error_id: 0 }))

    resolveRequest({ ok: true, request_id: 78 })
    await flushPromises()
    await nextTick()
    expect(bodyDom().find('[data-test="td-password-waiting"]').exists()).toBe(true)
    expect(bodyDom().find('[data-test="td-password-result"]').exists()).toBe(false)

    await vi.advanceTimersByTimeAsync(TD_PASSWORD_UPDATE_TIMEOUT_MS)
    await nextTick()
    expect(bodyDom().find('[data-test="td-password-unconfirmed"]').exists()).toBe(true)
  })

  it('等待中手动关闭：清空状态并取消定时器；关闭后迟到的匹配结果不改状态', async () => {
    const w = mountDialog()
    await fill()
    vi.useFakeTimers()
    vi.mocked(tdApi.changeAccountPassword).mockResolvedValue({ ok: true, request_id: 42 })
    await bodyDom().find('[data-test="td-password-submit"]').trigger('click')
    await flushPromises()

    await bodyDom().find('[data-test="td-password-close"]').trigger('click')
    await w.setProps({ open: false })
    await nextTick()
    notifyTdPasswordUpdate(passwordRsp({ request_id: 42, error_id: 0 }))
    await nextTick()
    await vi.advanceTimersByTimeAsync(TD_PASSWORD_UPDATE_TIMEOUT_MS)
    await w.setProps({ open: true })
    await nextTick()

    expect(bodyDom().find('[data-test="td-password-result"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="td-password-unconfirmed"]').exists()).toBe(false)
    expect(bodyDom().find('[data-test="td-password-waiting"]').exists()).toBe(false)
    expect((bodyDom().find('[data-test="td-password-old"]').element as HTMLInputElement).value).toBe('')
    expect((bodyDom().find('[data-test="td-password-new"]').element as HTMLInputElement).value).toBe('')
    expect((bodyDom().find('[data-test="td-password-confirm"]').element as HTMLInputElement).value).toBe('')
  })
})
