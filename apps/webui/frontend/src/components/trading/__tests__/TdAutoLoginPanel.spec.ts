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
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import TdAutoLoginPanel from '../TdAutoLoginPanel.vue'
import { createMediaBlock, createStyleRuleBody } from './styleRuleBody'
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

// #850：jsdom 没有布局引擎，「时段行固定行高 + 悬停底色」只能对 SFC 源码的规则体做文本断言
// （与四张交易数据表同一范式，helper 见 styleRuleBody.ts）。
const panelSource = readFileSync(
  join(dirname(fileURLToPath(import.meta.url)), '..', 'TdAutoLoginPanel.vue'),
  'utf8',
)
const styleRuleBody = createStyleRuleBody(panelSource, 'TdAutoLoginPanel.vue')
const mediaBlock = createMediaBlock(panelSource, 'TdAutoLoginPanel.vue')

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
    expect(w.get('[data-test="td-auto-login-toggle"] input[type="checkbox"]').element).toHaveProperty('checked', true)
    expect(w.get('[data-test="td-auto-login-state"]').text()).toBe('已启用')
    const items = w.findAll('.td-auto-login__item')
    expect(items).toHaveLength(2)
    expect(items[0].text()).toContain('08:45')
    expect(items[0].text()).toContain('15:45')
  })

  // #850：启用控件不再是「靠文案与配色切换形态的按钮」，而是复选框语义的开关。
  it('「已启用」是复选框语义的开关（sm 变体），不是按钮', () => {
    seedAutoLogin()
    const w = mountPanel()
    const toggle = w.get('[data-test="td-auto-login-toggle"]')
    expect(toggle.element.tagName).toBe('LABEL')
    expect(toggle.classes()).toContain('ds-switch')
    expect(toggle.classes()).toContain('ds-switch--sm')
    expect(toggle.find('button').exists()).toBe(false)
    const input = toggle.find('input[type="checkbox"]')
    expect(input.exists()).toBe(true)
    // 纯图形开关读数屏名称：label prop 落到内部 input 的 aria-label
    expect(input.attributes('aria-label')).toContain('自动登录')
    // 可见状态文案仍保留（颜色之外还有文字，灰度/色盲下也能读）
    expect(w.get('[data-test="td-auto-login-state"]').text()).toBe('已启用')
  })

  it('未启用时开关未勾选、状态文案为「未启用」', () => {
    seedAutoLogin({ enabled: false })
    const w = mountPanel()
    expect(w.get('[data-test="td-auto-login-toggle"] input[type="checkbox"]').element).toHaveProperty('checked', false)
    expect(w.get('[data-test="td-auto-login-state"]').text()).toBe('未启用')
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
    // 不知道就不摆出状态：既不渲染开关，也不渲染「未启用」文案（否则与「当前值未知」矛盾）
    expect(w.find('[data-test="td-auto-login-toggle"]').exists()).toBe(false)
    expect(w.find('[data-test="td-auto-login-state"]').exists()).toBe(false)
  })

  it('镜像尚未到达（无条目）也走「当前值未知」', () => {
    const w = mountPanel()
    expect(w.find('[data-test="td-auto-login-unavailable"]').exists()).toBe(true)
  })

  it('切换开关走全量提交（取 emitted 的新值 + 现有 schedules）', async () => {
    seedAutoLogin()
    vi.mocked(tdGatewaysApi.setAutoLogin).mockResolvedValue({ ok: true })
    const w = mountPanel()
    await w.get('[data-test="td-auto-login-toggle"] input[type="checkbox"]').setValue(false)
    expect(tdGatewaysApi.setAutoLogin).toHaveBeenCalledWith(GATEWAY, {
      enabled: false,
      schedules: [
        { login_time: '08:45', logout_time: '15:45' },
        { login_time: '20:45', logout_time: '02:33' },
      ],
    })
  })

  // #850 AC：提交期间显示等待态且不可重复触发；服务端确认后才改变状态。
  it('非乐观：提交期间显示等待态且不可重复触发，RTN 到达才改状态', async () => {
    seedAutoLogin()
    vi.mocked(tdGatewaysApi.setAutoLogin).mockResolvedValue({ ok: true })
    const store = useTdAccountsStore()
    const w = mountPanel()
    await w.get('[data-test="td-auto-login-toggle"] input[type="checkbox"]').setValue(false)
    await flushPromises()

    // 已提交，但镜像未变、pending 仍在 → 开关呈等待态且被禁用
    expect(store.autoLoginPending.has(GATEWAY)).toBe(true)
    const pendingToggle = w.get('[data-test="td-auto-login-toggle"]')
    expect(pendingToggle.classes()).toContain('ds-switch--pending')
    expect(pendingToggle.find('input[type="checkbox"]').element).toHaveProperty('disabled', true)
    // 等待态下再次操作不得重复提交
    await pendingToggle.find('input[type="checkbox"]').trigger('change')
    expect(tdGatewaysApi.setAutoLogin).toHaveBeenCalledTimes(1)
    // 非乐观：服务端未回报前状态文案与勾选值都保持旧值
    expect(pendingToggle.find('input[type="checkbox"]').element).toHaveProperty('checked', true)
    expect(w.get('[data-test="td-auto-login-state"]').text()).toBe('已启用')

    // RTN 到达（WS auto_login）→ 权威覆盖 + 清 pending
    store.applyAutoLogin(GATEWAY, {
      enabled: false,
      schedules: [{ login_time: '08:45', logout_time: '15:45' }],
    })
    await flushPromises()
    expect(store.autoLoginPending.has(GATEWAY)).toBe(false)
    expect(store.autoLogins[GATEWAY].enabled).toBe(false)
    const settled = w.get('[data-test="td-auto-login-toggle"]')
    expect(settled.classes()).not.toContain('ds-switch--pending')
    expect(settled.find('input[type="checkbox"]').element).toHaveProperty('checked', false)
    expect(w.get('[data-test="td-auto-login-state"]').text()).toBe('未启用')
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

  // #850 AC：删除最后一个时段后，常驻行内提示「已恢复网关内置默认排程」——空数组的语义是
  // 回落到网关内置默认排程（列表会自己长回来），不说清会被当成删除失败。对齐行情侧
  // ScheduleManager 的成熟形态：提交成功后由提交侧返值驱动提示，不做 RTN 侧判断（否则每次
  // 上报都会提示），也不用瞬态 toast（ADR 0080 决策 4）。
  it('删光最后一个时段：出现常驻行内提示「已恢复网关内置默认排程」（不弹 toast）', async () => {
    seedAutoLogin({ schedules: [{ login_time: '08:45', logout_time: '15:45' }] })
    vi.mocked(tdGatewaysApi.setAutoLogin).mockResolvedValue({ ok: true })
    const toast = useToastStore()
    const infoSpy = vi.spyOn(toast, 'info')
    const w = mountPanel()

    expect(w.find('[data-test="td-auto-login-restore-notice"]').exists()).toBe(false)
    await w.get('.td-auto-login__remove').trigger('click')
    await flushPromises()

    expect(tdGatewaysApi.setAutoLogin).toHaveBeenCalledWith(GATEWAY, {
      enabled: true,
      schedules: [],
    })
    // ADR 0080 决策 4：操作受理回执不弹本地 toast
    expect(infoSpy).not.toHaveBeenCalled()

    const notice = w.get('[data-test="td-auto-login-restore-notice"]')
    expect(notice.text()).toBe('已恢复网关内置默认排程')
    expect(notice.attributes('role')).toBe('status')

    // RTN 到达后镜像为空：提示仍在（常驻），不再叠加一条同义的通用空态文案
    useTdAccountsStore().applyAutoLogin(GATEWAY, { enabled: true, schedules: [] })
    await flushPromises()
    expect(w.get('[data-test="td-auto-login-restore-notice"]').text()).toBe('已恢复网关内置默认排程')
    expect(w.find('[data-test="td-auto-login-empty"]').exists()).toBe(false)
  })

  it('删掉非最后一个时段不显示「已恢复默认排程」提示', async () => {
    seedAutoLogin()
    vi.mocked(tdGatewaysApi.setAutoLogin).mockResolvedValue({ ok: true })
    const w = mountPanel()
    await w.findAll('.td-auto-login__remove')[0].trigger('click')
    await flushPromises()
    expect(w.find('[data-test="td-auto-login-restore-notice"]').exists()).toBe(false)
  })

  // 提示由「提交成功」返值守卫：失败时 30s 后 RTN / 用户重试都会让提示文案撒谎，必须不显示
  it('删空提交失败：不显示「已恢复默认排程」（提示只在提交被受理后出现）', async () => {
    seedAutoLogin({ schedules: [{ login_time: '08:45', logout_time: '15:45' }] })
    vi.mocked(tdGatewaysApi.setAutoLogin).mockRejectedValue(new Error('boom'))
    const w = mountPanel()
    await w.get('.td-auto-login__remove').trigger('click')
    await flushPromises()
    expect(w.find('[data-test="td-auto-login-restore-notice"]').exists()).toBe(false)
    // 失败不留常驻假事实：镜像未变，时段行仍在
    expect(w.findAll('.td-auto-login__item')).toHaveLength(1)
  })

  it('出现「已恢复默认排程」后再成功添加时段，提示被清掉（不残留过期事实）', async () => {
    seedAutoLogin({ schedules: [{ login_time: '08:45', logout_time: '15:45' }] })
    vi.mocked(tdGatewaysApi.setAutoLogin).mockResolvedValue({ ok: true })
    const w = mountPanel()
    await w.get('.td-auto-login__remove').trigger('click')
    await flushPromises()
    expect(w.find('[data-test="td-auto-login-restore-notice"]').exists()).toBe(true)

    // 非乐观：RTN 到达（镜像变空）后才允许下一次写操作
    useTdAccountsStore().applyAutoLogin(GATEWAY, { enabled: true, schedules: [] })
    await flushPromises()

    // 添加一条新时段（成功）→ 旧提示不再成立
    await w.get('[data-test="td-auto-login-add"]').trigger('click')
    await w.get('[data-test="td-auto-login-submit"]').trigger('click')
    await flushPromises()
    expect(w.find('[data-test="td-auto-login-restore-notice"]').exists()).toBe(false)
  })

  // 清除同样由 `if (ok)` 守卫：添加失败时不能把提示清掉——失败意味着默认排程仍是当前事实
  it('恢复提示后添加失败：提示保留（失败不清除）', async () => {
    seedAutoLogin({ schedules: [{ login_time: '08:45', logout_time: '15:45' }] })
    vi.mocked(tdGatewaysApi.setAutoLogin).mockResolvedValueOnce({ ok: true }) // 删除成功 → 出提示
    const w = mountPanel()
    await w.get('.td-auto-login__remove').trigger('click')
    await flushPromises()
    useTdAccountsStore().applyAutoLogin(GATEWAY, { enabled: true, schedules: [] })
    await flushPromises()
    expect(w.find('[data-test="td-auto-login-restore-notice"]').exists()).toBe(true)

    vi.mocked(tdGatewaysApi.setAutoLogin).mockRejectedValueOnce(new Error('boom')) // 添加失败
    await w.get('[data-test="td-auto-login-add"]').trigger('click')
    await w.get('[data-test="td-auto-login-submit"]').trigger('click')
    await flushPromises()
    expect(w.find('[data-test="td-auto-login-restore-notice"]').exists()).toBe(true)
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

  // #850 AC：整组开关与逐行删除视觉分层——组控件在带分隔线的标题区，时段行在「自定义时段」
  // 分节下；删除按钮只存在于行内，不与组开关同处一行，也不靠「两个各自贴右」暗示层级。
  it('整组开关与逐行删除分层：组控件在标题区、行删除只属于时段行', () => {
    seedAutoLogin()
    const w = mountPanel()
    const header = w.get('.td-auto-login__hd')
    expect(header.find('[data-test="td-auto-login-toggle"]').exists()).toBe(true)
    expect(header.find('.td-auto-login__remove').exists()).toBe(false)
    expect(header.find('[data-test="td-auto-login-add"]').exists()).toBe(false)

    expect(w.get('.td-auto-login__section-title').text()).toBe('自定义时段')
    const items = w.findAll('.td-auto-login__item')
    expect(items).toHaveLength(2)
    for (const item of items) expect(item.find('.td-auto-login__remove').exists()).toBe(true)
  })

  it('时段行统一最小行高 + 悬停底色（对齐行情侧同型区块）', () => {
    const item = styleRuleBody('.td-auto-login__item')
    expect(item).toContain('display: flex')
    // 固定 30px 在 touch 下会与 44px 的删除按钮互相溢出（相邻行命中区重叠），
    // 所以用 min-height：细指针下仍是 30px，触摸设备下行可随按钮长高
    expect(item).toContain('min-height: 30px')
    expect(item).not.toMatch(/(?<!min-)height: 30px/)
    expect(item).toContain('border-radius: var(--radius-6)')
    // hover 底色包在 @media (hover: hover) 里（触摸设备防粘滞 hover，P5-T3 规范）
    const hoverBlock = mediaBlock('(hover: hover)')
    expect(hoverBlock).toContain('.td-auto-login__item:hover')
    expect(hoverBlock).toContain('background: var(--bg-overlay-l1)')
  })

  it('标题区用分隔线与时段列表分层（不是靠右对齐暗示层级）', () => {
    const header = styleRuleBody('.td-auto-login__hd')
    expect(header).toContain('border-bottom: 1px solid var(--border-neutral-l1)')
    expect(header).toContain('padding-bottom: var(--spacer-6)')
  })

  it('非 admin：开关与增删按钮禁用并给原因', () => {
    seedAutoLogin()
    const w = mountPanel(false)
    const toggle = w.get('[data-test="td-auto-login-toggle"]')
    expect(toggle.find('input[type="checkbox"]').attributes('disabled')).toBeDefined()
    expect(toggle.attributes('title')).toContain('管理员')
    // 只读态仍如实显示状态（禁用不等于隐藏事实）
    expect(w.get('[data-test="td-auto-login-state"]').text()).toBe('已启用')
    expect(w.get('[data-test="td-auto-login-add"]').attributes('disabled')).toBeDefined()
    expect(w.findAll('.td-auto-login__remove')[0].attributes('disabled')).toBeDefined()
  })

  it('提交失败：状态自动回退（仍为已启用），失败文案写 store.error，面板不重复弹', async () => {
    seedAutoLogin()
    vi.mocked(tdGatewaysApi.setAutoLogin).mockRejectedValue(new Error('boom'))
    const store = useTdAccountsStore()
    const w = mountPanel()
    await w.get('[data-test="td-auto-login-toggle"] input[type="checkbox"]').setValue(false)
    await flushPromises()
    // 失败反馈仍在：store.error 由交易账户页的 watcher 转成唯一一条 error toast（不静默）
    expect(store.error).toBe('boom')
    // 组件不再自己弹一条（单一失败出口，避免同一条失败弹两遍）
    expect(useToastStore().items.some(t => t.level === 'error')).toBe(false)
    // 失败自动回退：props 未变 → 开关回到已勾选，等待态清除
    const toggle = w.get('[data-test="td-auto-login-toggle"]')
    expect(toggle.classes()).not.toContain('ds-switch--pending')
    expect(toggle.find('input[type="checkbox"]').element).toHaveProperty('checked', true)
    expect(w.get('[data-test="td-auto-login-state"]').text()).toBe('已启用')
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

describe('TdAutoLoginPanel 左聚布局（#1120）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    tdAutoLoginPending.__resetForTests()
  })

  it('标题行：标题、状态文案与开关紧邻左聚，不再被推向两端', () => {
    seedAutoLogin()
    const w = mountPanel()
    const header = w.get('.td-auto-login__hd')
    const kids = Array.from(header.element.children)
    expect(kids).toHaveLength(2)
    expect(kids[0].classList.contains('td-auto-login__title')).toBe(true)
    expect(kids[1].classList.contains('td-auto-login__control')).toBe(true)
    expect(Array.from(kids[1].children).map(el => el.getAttribute('data-test'))).toEqual([
      'td-auto-login-state',
      'td-auto-login-toggle',
    ])

    const hd = styleRuleBody('.td-auto-login__hd')
    expect(hd).toContain('justify-content: flex-start')
    expect(hd).not.toContain('space-between')
  })

  it('时段行：时间 → 时间 → 跨午夜标签 → 删除按钮紧跟，删除不再被 margin-left:auto 推远', () => {
    seedAutoLogin()
    const w = mountPanel()
    const items = w.findAll('.td-auto-login__item')
    expect(items).toHaveLength(2)
    const classes = (i: number) => Array.from(items[i].element.children).map(el => el.className)
    expect(classes(0)).toHaveLength(4)
    expect(classes(0)[0]).toContain('td-auto-login__time')
    expect(classes(0)[1]).toContain('td-auto-login__arrow')
    expect(classes(0)[2]).toContain('td-auto-login__time')
    expect(classes(0)[3]).toContain('td-auto-login__remove')
    expect(classes(1)).toHaveLength(5)
    expect(classes(1)[3]).toContain('td-auto-login__overnight')
    expect(classes(1)[4]).toContain('td-auto-login__remove')

    expect(panelSource).not.toMatch(/margin-left:\s*auto/)
    expect(panelSource).not.toMatch(/\.td-auto-login__remove\s*\{/)
  })

  it('宽屏区块设最大宽度，保留行 hover 与 coarse 44px 命中区所需类', () => {
    expect(styleRuleBody('.td-auto-login')).toContain('max-width: 560px')
    expect(mediaBlock('(hover: hover)')).toContain('background: var(--bg-overlay-l1)')

    seedAutoLogin()
    const w = mountPanel()
    const remove = w.findAll('.td-auto-login__remove')[0]
    expect(remove.classes()).toEqual(expect.arrayContaining(['ds-btn--sm', 'ds-btn--icon']))
    expect(w.get('[data-test="td-auto-login-toggle"]').classes())
      .toEqual(expect.arrayContaining(['ds-switch', 'ds-switch--sm']))
  })
})
