// 交易接口自动登录/登出排程面板（#524；契约 rest §2.10 / 契约 auto-login）。
//
// 固定这些事实：
// - 排程是**进程级**：面板放在接口卡片级，不按账户行渲染；
// - 非乐观提交：HTTP 成功后仍 pending，直到 `RTN_AUTO_LOGIN`（WS auto_login）到达；
// - `source=unavailable`（网关未运行/镜像未到）时如实说「当前值未知」，不假装空排程；
// - 非 admin 只读：开关与增删按钮禁用并给原因；
// - 提交前挡「登录时间 == 登出时间」（契约：会话区间必须非空），后端仍会权威校验；
// - 添加弹窗两个 TimePicker 各有一个程序化关联的 <label for>（#539 B2 / checklist A9）。
import { describe, it, expect, vi, beforeEach } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import TdAutoLoginPanel from '../TdAutoLoginPanel.vue'
import {
  TD_AUTO_LOGIN_PENDING_PREFIX,
  tdAutoLoginPending,
  useTdAccountsStore,
} from '@/stores/tdAccounts'
import { useToastStore } from '@/stores/toast'
import { tdGatewaysApi } from '@/api/tdGateways'

vi.mock('@/api/td', () => ({ tdApi: {} }))

vi.mock('@/api/tdGateways', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/api/tdGateways')>()
  return {
    ...actual,
    tdGatewaysApi: {
      getAutoLogin: vi.fn(),
      setAutoLogin: vi.fn(),
    },
  }
})

const stubs = {
  Icon: { props: ['name', 'size'], template: '<span class="icon" />' },
  Modal: {
    props: ['open', 'title'],
    template: '<div v-if="open" class="modal-stub"><slot /></div>',
  },
  // TimePicker 用原生 input 模拟：暴露 v-model；`id` 必须落到内部可标注元素上
  // （真实组件把外部传入的 id 显式绑到内部 `<button>`，见 TimePicker.vue 的 props 注释）。
  TimePicker: {
    props: ['modelValue', 'id'],
    emits: ['update:modelValue'],
    template: '<input class="time-picker-stub" :id="id" :value="modelValue" @input="$emit(\'update:modelValue\', $event.target.value)" />',
  },
}

const GATEWAY = 'dztd_ctp'

function mountPanel(canWrite = true) {
  return mount(TdAutoLoginPanel, {
    props: { gateway: GATEWAY, canWrite },
    global: { stubs },
  })
}

function seedAutoLogin(overrides: Partial<{ enabled: boolean; schedules: unknown[]; source: string }> = {}) {
  const store = useTdAccountsStore()
  store.autoLogins[GATEWAY] = {
    enabled: true,
    schedules: [
      { login_time: '08:45', logout_time: '15:45' },
      { login_time: '20:45', logout_time: '02:33' },
    ],
    source: 'mirror',
    ...overrides,
  } as never
}

describe('TdAutoLoginPanel 交易接口排程', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    // 排程 pending 是模块级 usePending 单例（跨 pinia 实例存活）：用例间必须重置，
    // 否则上一个用例的非乐观 pending 会让下一个用例的按钮一直 disabled。
    tdAutoLoginPending.__resetForTests()
  })

  it('显示已启用状态与时段列表', () => {
    seedAutoLogin()
    const w = mountPanel()
    expect(w.get('[data-test="td-auto-login-toggle"]').text()).toBe('已启用')
    const items = w.findAll('.td-auto-login__item')
    expect(items).toHaveLength(2)
    expect(items[0].text()).toContain('08:45')
    expect(items[0].text()).toContain('15:45')
  })

  it('未启用时开关显示「未启用」', () => {
    seedAutoLogin({ enabled: false })
    const w = mountPanel()
    expect(w.get('[data-test="td-auto-login-toggle"]').text()).toBe('未启用')
  })

  it('跨午夜时段标注「跨午夜」', () => {
    seedAutoLogin({
      schedules: [{ login_time: '20:45', logout_time: '02:33' }],
    })
    const w = mountPanel()
    expect(w.get('.td-auto-login__item').text()).toContain('跨午夜')
  })

  it('source=unavailable 时如实提示「当前值未知」，不渲染可编辑列表', () => {
    seedAutoLogin({ source: 'unavailable', enabled: false, schedules: [] })
    const w = mountPanel()
    expect(w.find('[data-test="td-auto-login-unavailable"]').exists()).toBe(true)
    expect(w.findAll('.td-auto-login__item')).toHaveLength(0)
    expect(w.find('[data-test="td-auto-login-add"]').exists()).toBe(false)
  })

  it('镜像尚未到达（无条目）也走「当前值未知」', () => {
    const w = mountPanel()
    expect(w.find('[data-test="td-auto-login-unavailable"]').exists()).toBe(true)
  })

  it('切开关走全量提交（enabled 取反 + 现有 schedules）', async () => {
    seedAutoLogin()
    vi.mocked(tdGatewaysApi.setAutoLogin).mockResolvedValue({ ok: true })
    const w = mountPanel()
    await w.get('[data-test="td-auto-login-toggle"]').trigger('click')
    expect(tdGatewaysApi.setAutoLogin).toHaveBeenCalledWith(GATEWAY, {
      enabled: false,
      schedules: [
        { login_time: '08:45', logout_time: '15:45' },
        { login_time: '20:45', logout_time: '02:33' },
      ],
    })
  })

  it('非乐观：HTTP 成功后 pending 保持，直到 RTN_AUTO_LOGIN 到达才清', async () => {
    seedAutoLogin()
    vi.mocked(tdGatewaysApi.setAutoLogin).mockResolvedValue({ ok: true })
    const store = useTdAccountsStore()
    const w = mountPanel()
    await w.get('[data-test="td-auto-login-toggle"]').trigger('click')
    await flushPromises()
    // 已提交，但镜像未变、pending 仍在
    expect(store.autoLoginPending.has(GATEWAY)).toBe(true)

    // RTN 到达（WS auto_login）→ 权威覆盖 + 清 pending
    store.applyAutoLogin(GATEWAY, {
      enabled: false,
      schedules: [{ login_time: '08:45', logout_time: '15:45' }],
    })
    expect(store.autoLoginPending.has(GATEWAY)).toBe(false)
    expect(store.autoLogins[GATEWAY].enabled).toBe(false)
  })

  it('删除时段提交剩余列表', async () => {
    seedAutoLogin()
    vi.mocked(tdGatewaysApi.setAutoLogin).mockResolvedValue({ ok: true })
    const w = mountPanel()
    await w.findAll('.td-auto-login__remove')[0].trigger('click')
    expect(tdGatewaysApi.setAutoLogin).toHaveBeenCalledWith(GATEWAY, {
      enabled: true,
      schedules: [{ login_time: '20:45', logout_time: '02:33' }],
    })
  })

  // #530 M4：契约 auto-login 的 `schedules: []` = 回落网关内置默认排程，不是「清空」。
  // 删掉最后一条时段后列表会自己长回来——该说明改由面板空态文案承载（ADR 0080 决策 4
  // 删除操作回执 toast），本用例钉住「提交空表 + 不弹本地 toast + 空态文案仍在」三段。
  it('删光最后一个时段：提交空表，说明由空态文案承载（不弹本地 toast）', async () => {
    seedAutoLogin({ schedules: [{ login_time: '08:45', logout_time: '15:45' }] })
    vi.mocked(tdGatewaysApi.setAutoLogin).mockResolvedValue({ ok: true })
    const toast = useToastStore()
    const infoSpy = vi.spyOn(toast, 'info')
    const w = mountPanel()

    await w.get('.td-auto-login__remove').trigger('click')
    await flushPromises()

    expect(tdGatewaysApi.setAutoLogin).toHaveBeenCalledWith(GATEWAY, {
      enabled: true,
      schedules: [],
    })
    // ADR 0080 决策 4：操作受理回执不弹本地 toast
    expect(infoSpy).not.toHaveBeenCalled()

    // RTN 到达后镜像为空 → 空态文案负责说明「回落到内置默认排程」（#530 M4 的防误解提示）
    useTdAccountsStore().applyAutoLogin(GATEWAY, { enabled: true, schedules: [] })
    await flushPromises()
    expect(w.get('[data-test="td-auto-login-empty"]').text()).toContain('内置默认排程')
  })

  it('mirror 为空表时文案说明「使用内置默认排程」，不写「不会自动登录」', () => {
    seedAutoLogin({ schedules: [] })
    const w = mountPanel()
    const empty = w.get('[data-test="td-auto-login-empty"]').text()
    expect(empty).toContain('内置默认排程')
    expect(empty).not.toContain('不会自动登录')
  })

  // #539 B2：两个 TimePicker 必须各有 <label for> 且各自独立 fieldId。
  // 旧实现用 <span> 且登出那个连 id 都没传——`form-control-has-label` 是 eslint error，
  // 注释里「组件自带 aria-label 已足够」更是与 TimePicker.vue（零个 aria-label）矛盾。
  it('添加弹窗：两个时间控件各有一个程序化关联的 label（for/id 配对且互不相同）', async () => {
    seedAutoLogin({ schedules: [] })
    const w = mountPanel()
    await w.get('[data-test="td-auto-login-add"]').trigger('click')

    const labels = w.findAll('.td-auto-login__label')
    expect(labels).toHaveLength(2)
    expect(labels.map(l => l.text())).toEqual(['登录时间', '登出时间'])

    const forIds = labels.map(l => l.attributes('for'))
    expect(forIds.every(Boolean), 'label 缺少 for').toBe(true)
    expect(new Set(forIds).size, '两个 label 指向同一个控件').toBe(2)

    // 每个 for 都真的解析到弹窗内的一个可标注元素（不只断言属性存在）
    const pickers = w.findAll('.time-picker-stub')
    expect(pickers).toHaveLength(2)
    for (const [i, id] of forIds.entries()) {
      const target = w.find(`#${id}`)
      expect(target.exists(), `label for=${id} 解析不到元素`).toBe(true)
      expect(target.element).toBe(pickers[i].element)
    }
  })

  it('添加时段：登录时间等于登出时间被前端挡住，不发请求', async () => {
    seedAutoLogin({ schedules: [] })
    const w = mountPanel()
    await w.get('[data-test="td-auto-login-add"]').trigger('click')
    // 默认 08:45 / 15:45，把登出改成同一个时间
    const inputs = w.findAll('.time-picker-stub')
    expect(inputs).toHaveLength(2)
    await inputs[1].setValue('08:45')
    await w.get('[data-test="td-auto-login-submit"]').trigger('click')
    expect(tdGatewaysApi.setAutoLogin).not.toHaveBeenCalled()
    expect(w.find('.td-auto-login__error').text()).toContain('不能等于')
  })

  it('非 admin：开关与增删按钮禁用并给原因', () => {
    seedAutoLogin()
    const w = mountPanel(false)
    expect(w.get('[data-test="td-auto-login-toggle"]').attributes('disabled')).toBeDefined()
    expect(w.get('[data-test="td-auto-login-toggle"]').attributes('title')).toContain('管理员')
    expect(w.get('[data-test="td-auto-login-add"]').attributes('disabled')).toBeDefined()
    expect(w.findAll('.td-auto-login__remove')[0].attributes('disabled')).toBeDefined()
  })

  it('提交失败：失败文案写 store.error（页面统一 error toast 承载），面板不重复弹', async () => {
    seedAutoLogin()
    vi.mocked(tdGatewaysApi.setAutoLogin).mockRejectedValue(new Error('boom'))
    const store = useTdAccountsStore()
    const w = mountPanel()
    await w.get('[data-test="td-auto-login-toggle"]').trigger('click')
    await flushPromises()
    // 失败反馈仍在：store.error 由交易账户页的 watcher 转成唯一一条 error toast（不静默）
    expect(store.error).toBe('boom')
    // 组件不再自己弹一条（单一失败出口，避免同一条失败弹两遍）
    expect(useToastStore().items.some(t => t.level === 'error')).toBe(false)
  })
})

describe('tdAccounts.applyAutoLogin 分流与守卫', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    tdAutoLoginPending.__resetForTests()
  })

  it('只接受 dztd_* 网关（md 的排程不得写进 td 镜像）', () => {
    const store = useTdAccountsStore()
    store.applyAutoLogin('dzmd_ctp', { enabled: true, schedules: [] })
    expect(store.autoLogins['dzmd_ctp']).toBeUndefined()
  })

  it('载荷缺 enabled / schedules 非数组时整条丢弃，不半覆盖', () => {
    const store = useTdAccountsStore()
    store.applyAutoLogin(GATEWAY, { enabled: true, schedules: [{ login_time: '08:45', logout_time: '15:45' }] })
    const before = store.autoLogins[GATEWAY]
    store.applyAutoLogin(GATEWAY, { schedules: [] })   // 缺 enabled
    store.applyAutoLogin(GATEWAY, { enabled: false, schedules: 'x' })  // schedules 非数组
    expect(store.autoLogins[GATEWAY]).toBe(before)
  })

  it('RTN 到达清 pending', async () => {
    const store = useTdAccountsStore()
    await tdAutoLoginPending.run(
      `${TD_AUTO_LOGIN_PENDING_PREFIX}${GATEWAY}`,
      async () => ({ ok: true }),
    )
    expect(store.autoLoginPending.has(GATEWAY)).toBe(true)

    store.applyAutoLogin(GATEWAY, { enabled: false, schedules: [] })
    expect(store.autoLoginPending.has(GATEWAY)).toBe(false)
  })
})
