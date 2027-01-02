import { describe, it, expect, vi, beforeEach, afterEach, beforeAll } from 'vitest'
import { mount, flushPromises, type VueWrapper, type DOMWrapper } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import { useAuthStore } from '@/stores/auth'
import { useUserManagementStore } from '@/stores/userManagement'
import { useToastStore } from '@/stores/toast'
import type { IpEntryView, UserView } from '@/stores/userManagement'
import type { LoginHistoryEntry } from '@/types/api'
import { usersApi } from '@/api/users'
import { securityApi } from '@/api/security'
import { runDataRecovery } from '@/composables/dataRecovery'
import UserManagementView from '../UserManagementView.vue'

// jsdom 缺 IntersectionObserver（登录历史无限滚动用）
class IOStub {
  observe(): void {}
  unobserve(): void {}
  disconnect(): void {}
  takeRecords(): IntersectionObserverEntry[] { return [] }
}
beforeAll(() => {
  ;(globalThis as Record<string, unknown>).IntersectionObserver = IOStub
})

// stub 子组件（Modal 模拟真实 v-if="open"：未打开时 slot 不渲染，避免"即使 open 逻辑坏掉也通过"）
const sharedStubs = {
  Icon: { template: '<span class="icon" />' },
  Modal: { props: ['open', 'title'], emits: ['close'], template: '<div v-if="open" class="modal-stub"><slot /></div><div v-if="open" class="modal-footer-stub"><slot name="footer" /></div>' },
  Dropdown: { props: ['modelValue'], template: '<span class="dropdown-stub">{{ modelValue }}</span>' },
  SyncSwitch: { props: ['modelValue', 'pending'], emits: ['change'], template: '<button type="button" class="sync-switch" @click="$emit(\'change\', !modelValue)" />' },
  SyncSelect: { props: ['items', 'modelValue'], emits: ['change'], template: '<button type="button" class="sync-select" @click="$emit(\'change\', \'blacklist\')">{{ modelValue }}</button>' },
}

function fakeUser(
  id: number,
  username: string,
  role: 'admin' | 'user' = 'user',
  status: 'online' | 'offline' | 'disabled' | 'locked' = 'offline',
): UserView {
  return {
    id, username, display_name: username, email: `${username}@x.com`, role, status,
    last_login_at: '2026-08-21 10:00:00', created_at: '2026-08-01',
    actionPending: false, removePending: false,
  }
}

describe('UserManagementView', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    const store = useUserManagementStore()
    // 阻断真实 API 拉取
    vi.spyOn(store, 'loadAll').mockResolvedValue()
  })

  it('渲染用户管理标题', () => {
    const w = mount(UserManagementView, { global: { stubs: sharedStubs } })
    expect(w.text()).toContain('访问控制')
    expect(w.text()).toContain('用户管理')
  })

  it('空用户列表显示共 0 个用户', async () => {
    const w = mount(UserManagementView, { global: { stubs: sharedStubs } })
    await flushPromises()
    expect(w.text()).toContain('共 0 个用户')
  })

  it('登录历史失败原因与登录页共用中文映射（未知 reason 原样回退）', async () => {
    const store = useUserManagementStore()
    store.loginHistory = [
      { id: 1, username: 'alice', ip: '1.2.3.4', success: false, reason: 'invalid_credentials', created_at: '2026-08-21 10:00:00' },
      { id: 2, username: 'bob', ip: '1.2.3.5', success: false, reason: 'custom_reason', created_at: '2026-08-21 10:01:00' },
    ]
    const w = mount(UserManagementView, { global: { stubs: sharedStubs } })
    await flushPromises()
    // 契约 rest §2.1: 机器码 → 中文（与登录页同源），不展示 snake_case
    expect(w.text()).toContain('用户名或密码错误')
    expect(w.text()).not.toContain('invalid_credentials')
    // 未知 reason 保持原样回退（登录历史可能含后端新增/历史遗留 code）
    expect(w.text()).toContain('custom_reason')
  })

  it('列表渲染用户并按搜索框过滤', async () => {
    const store = useUserManagementStore()
    store.users = [fakeUser(1, 'alice', 'admin'), fakeUser(2, 'bob')]
    const w = mount(UserManagementView, { global: { stubs: sharedStubs } })
    await flushPromises()
    expect(w.text()).toContain('alice')
    expect(w.text()).toContain('bob')
    // 搜索 bob
    const search = w.find('input[placeholder*="搜索用户名"]')
    await search.setValue('bob')
    await w.vm.$nextTick()
    expect(w.text()).toContain('bob')
    expect(w.text()).not.toContain('alice')
  })

  it('打开添加用户 modal 时默认保存按钮禁用（空用户名）', async () => {
    const w = mount(UserManagementView, { global: { stubs: sharedStubs } })
    await flushPromises()
    // Modal 未打开时 slot 不应渲染
    expect(w.findAll('button').find(b => b.text() === '保存')).toBeUndefined()

    const addBtn = w.findAll('button').find(b => b.text().includes('添加用户'))
    await addBtn!.trigger('click')
    await w.vm.$nextTick()
    const saveBtn = w.findAll('button').find(b => b.text() === '保存')
    expect(saveBtn?.attributes('disabled')).toBeDefined()
  })

  it('添加用户 Modal 的密码框是 type=password 且不再预填固定弱口令（#202）', async () => {
    const w = mount(UserManagementView, { global: { stubs: sharedStubs } })
    await flushPromises()
    await w.findAll('button').find(b => b.text().includes('添加用户'))!.trigger('click')
    await w.vm.$nextTick()

    const pwdInputs = w.findAll('.modal-stub input[type="password"]')
    expect(pwdInputs.length).toBeGreaterThan(0)
    // 明文框已全部清除：Modal 内不得出现承载口令的 type="text" 输入
    // （用户名/显示名称/邮箱仍是 text，故只针对密码标签后的输入断言类型）
    const pwd = pwdInputs[0]
    expect(pwd.attributes('autocomplete')).toBe('new-password')
    // 旧实现预填 88888888，新实现为空并强制管理员输入
    expect((pwd.element as HTMLInputElement).value).toBe('')
    expect(w.find('.modal-stub').text()).not.toContain('88888888')
    expect(w.find('.modal-stub').text()).toContain('密码长度至少 12 位')
  })

  it('重置密码 Modal 的密码框是 type=password（#202）', async () => {
    const store = useUserManagementStore()
    store.users = [fakeUser(1, 'alice', 'admin')]
    const w = mount(UserManagementView, { global: { stubs: sharedStubs } })
    await flushPromises()
    // 行内「重置密码」按钮是 icon-only（title 承载文案）
    const resetBtn = w.findAll('button[title="重置密码"]')[0]
    expect(resetBtn, '缺少重置密码按钮').toBeTruthy()
    await resetBtn!.trigger('click')
    await w.vm.$nextTick()

    const pwd = w.find('.modal-stub input[type="password"]')
    expect(pwd.exists()).toBe(true)
    expect(pwd.attributes('autocomplete')).toBe('new-password')
    expect(w.find('.modal-stub').text()).toContain('密码长度至少 12 位')
  })

  it('登录失败锁定开关切换调用 store.toggleLoginLockout，并以当前镜像值下发', async () => {
    const store = useUserManagementStore()
    const spy = vi.spyOn(store, 'toggleLoginLockout').mockResolvedValue()
    const w = mount(UserManagementView, { global: { stubs: sharedStubs } })
    await flushPromises()
    const sw = w.find('.sync-switch')
    expect(sw.exists()).toBe(true)
    expect(w.find('[data-test="um-lockout-state"]').text()).toBe('未启用')

    await sw.trigger('click')
    expect(spy).toHaveBeenCalledWith(true)

    // 模拟异步下发成功后镜像回推 true，再次点击应下发 false
    store.securityConfig.login_lockout_enabled = true
    await w.vm.$nextTick()
    expect(w.find('[data-test="um-lockout-state"]').text()).toBe('已启用')
    await sw.trigger('click')
    expect(spy).toHaveBeenLastCalledWith(false)
    expect(spy).toHaveBeenCalledTimes(2)
  })
})

describe('UserManagementView 删除用户二次确认（#204）', () => {
  beforeEach(() => {
    vi.restoreAllMocks()
    setActivePinia(createPinia())
    const store = useUserManagementStore()
    vi.spyOn(store, 'loadAll').mockResolvedValue()
  })

  function mountWithUsers(users: UserView[]): VueWrapper {
    const store = useUserManagementStore()
    store.users = users
    return mount(UserManagementView, { global: { stubs: sharedStubs } })
  }

  async function openRemoveModal(w: VueWrapper, username: string): Promise<void> {
    await w.find(`button[title="删除用户 ${username}"]`).trigger('click')
  }

  it('点击删除用户先弹确认, 取消后不发删除请求且用户保留', async () => {
    const store = useUserManagementStore()
    const spy = vi.spyOn(store, 'removeUser').mockResolvedValue(true)
    const w = mountWithUsers([fakeUser(2, 'bob')])
    await flushPromises()

    await openRemoveModal(w, 'bob')
    expect(spy).not.toHaveBeenCalled()
    // 断言限定在 Modal 内：列表行本身已渲染 bob, 用全量 w.text() 无法发现 Modal 漏用户名
    const modal = w.find('.modal-stub')
    expect(modal.exists()).toBe(true)
    expect(modal.text()).toContain('确认删除用户')
    expect(modal.text()).toContain('bob')
    expect(modal.text()).toContain('不可恢复')
    // #205 权限功能下线：确认文案不再提及权限配置
    expect(modal.text()).toContain('已登录会话会被断开')
    expect(modal.text()).not.toContain('权限配置将一并移除')
    expect(modal.text()).not.toContain('账户/策略权限')

    await w.findAll('button').find(b => b.text() === '取消')!.trigger('click')
    expect(spy).not.toHaveBeenCalled()
    expect(w.find('.modal-stub').exists()).toBe(false)
    expect(store.users.map(u => u.username)).toContain('bob')  // 取消不影响镜像
  })

  it('确认删除后走 store.removeUser, 成功后用户从列表消失且有成功提示', async () => {
    const store = useUserManagementStore()
    // mock API 边界而非 store 本身：用户从镜像消失由真实 store.removeUser 完成
    const removeSpy = vi.spyOn(usersApi, 'remove').mockResolvedValue(undefined)
    const w = mountWithUsers([fakeUser(1, 'alice', 'admin'), fakeUser(2, 'bob')])
    await flushPromises()

    await openRemoveModal(w, 'bob')
    const confirm = w.findAll('button').find(b => b.text() === '删除')!
    expect(confirm.classes()).toContain('ds-btn--danger')
    await confirm.trigger('click')
    await flushPromises()

    expect(removeSpy).toHaveBeenCalledWith(2)
    expect(store.users.map(u => u.username)).not.toContain('bob')
    expect(w.text()).not.toContain('bob')
    expect(w.find('.modal-stub').exists()).toBe(false)
    // 反馈走全局 toast store（与右侧 ToastContainer 同一实现，不再用页面局部 toast）
    const toast = useToastStore()
    expect(toast.items.some(t => t.message.includes('用户已删除'))).toBe(true)
  })

  it('删除失败保持 Modal 打开并提示真实错误', async () => {
    const store = useUserManagementStore()
    vi.spyOn(usersApi, 'remove').mockRejectedValue(new Error('boom'))
    const w = mountWithUsers([fakeUser(2, 'bob')])
    await flushPromises()

    await openRemoveModal(w, 'bob')
    await w.findAll('button').find(b => b.text() === '删除')!.trigger('click')
    await flushPromises()

    expect(w.find('.modal-stub').exists()).toBe(true)  // 失败保留 Modal
    expect(store.users.map(u => u.username)).toContain('bob')  // 镜像保留
    // 与兜底文案区分：真实 store.error 含「未删除，请重试」
    const toast = useToastStore()
    expect(toast.items.some(t => t.message.includes('未删除，请重试'))).toBe(true)
  })

  it('删除请求进行中确认/取消按钮禁用并显示删除中', async () => {
    const store = useUserManagementStore()
    let resolveRemove!: (ok: boolean) => void
    vi.spyOn(store, 'removeUser').mockImplementation(
      () => new Promise<boolean>((resolve) => { resolveRemove = resolve }),
    )
    const w = mountWithUsers([fakeUser(2, 'bob')])
    await flushPromises()

    await openRemoveModal(w, 'bob')
    await w.findAll('button').find(b => b.text() === '删除')!.trigger('click')
    await w.vm.$nextTick()

    const pending = w.findAll('button').find(b => b.text() === '删除中…')!
    expect(pending.attributes('disabled')).toBeDefined()
    const cancel = w.findAll('button').find(b => b.text() === '取消')!
    expect(cancel.attributes('disabled')).toBeDefined()

    resolveRemove(false)  // 结束挂起（失败保留 Modal 即可）
    await flushPromises()
    expect(w.find('.modal-stub').exists()).toBe(true)
  })
})

describe('UserManagementView 权限功能下线（#205）', () => {
  beforeEach(() => {
    vi.restoreAllMocks()
    setActivePinia(createPinia())
    const store = useUserManagementStore()
    vi.spyOn(store, 'loadAll').mockResolvedValue()
  })

  it('用户列表表头不含账户/策略权限列', async () => {
    const store = useUserManagementStore()
    store.users = [fakeUser(1, 'alice', 'admin')]
    const w = mount(UserManagementView, { global: { stubs: sharedStubs } })
    await flushPromises()
    const userTable = w.findAll('table.ds-table').find(t => t.text().includes('用户名'))!
    const headers = userTable.findAll('th').map(th => th.text())
    expect(headers).toEqual(['用户名', '显示名称', '角色', '状态', '最后登录', '操作'])
  })

  it('用户行不再显示「N 个账户 / N 个策略」入口', async () => {
    const store = useUserManagementStore()
    store.users = [fakeUser(1, 'alice', 'admin'), fakeUser(2, 'bob')]
    const w = mount(UserManagementView, { global: { stubs: sharedStubs } })
    await flushPromises()
    const userTable = w.findAll('table.ds-table').find(t => t.text().includes('用户名'))!
    const rows = userTable.findAll('tbody tr')
    expect(rows).toHaveLength(2)
    expect(rows[0].findAll('td')).toHaveLength(6)  // 权限两列已移除
    expect(w.text()).not.toMatch(/\d+ 个账户/)
    expect(w.text()).not.toMatch(/\d+ 个策略/)
    expect(w.findAll('button').some(b => /个账户|个策略/.test(b.text()))).toBe(false)
  })

  it('添加用户 Modal 不再渲染权限勾选区', async () => {
    const w = mount(UserManagementView, { global: { stubs: sharedStubs } })
    await flushPromises()
    await w.findAll('button').find(b => b.text().includes('添加用户'))!.trigger('click')
    await w.vm.$nextTick()
    const modal = w.find('.modal-stub')
    expect(modal.exists()).toBe(true)
    // 正向锚点：证明默认 slot 确实渲染（只有否定断言时 slot 整体消失仍会全绿）
    expect(modal.text()).toContain('用户名')
    // 两块权限勾选区（含全选）及其原型选项均已下线
    expect(modal.text()).not.toContain('账户权限')
    expect(modal.text()).not.toContain('策略权限')
    expect(modal.text()).not.toContain('CTP-主力账户')
    expect(modal.text()).not.toContain('IB-美股账户')
    expect(modal.text()).not.toContain('MACD_V3')
  })
})

describe('UserManagementView · 原生表格列宽（#1180，共享列宽引擎）', () => {
  const STORAGE_KEY = 'dztrader:table-column-state:v1:1'
  const USERS_PAGE = 'user-management:users'
  const BLACKLIST_PAGE = 'user-management:blacklist'
  const WHITELIST_PAGE = 'user-management:whitelist'
  const HISTORY_PAGE = 'user-management:login-history'
  const LONG_TEXT = 'x'.repeat(90)

  function setActiveUser(): void {
    const auth = useAuthStore()
    auth.user = {
      id: 1,
      username: 'admin',
      display_name: 'Admin',
      email: 'admin@example.com',
      role: 'admin',
      status: 'online',
      created_at: '2026-08-01',
    }
  }

  beforeEach(() => {
    vi.restoreAllMocks()
    setActivePinia(createPinia())
    localStorage.clear()
    const store = useUserManagementStore()
    vi.spyOn(store, 'loadAll').mockResolvedValue()
    setActiveUser()
  })

  afterEach(() => {
    localStorage.clear()
  })

  function mountView(): VueWrapper {
    return mount(UserManagementView, { global: { stubs: sharedStubs } })
  }

  /** 某 pageId 页条的宽度覆盖（直接读 localStorage，不经生产实现） */
  function pageWidths(pageId: string): Record<string, number> {
    const raw = localStorage.getItem(STORAGE_KEY)
    if (raw === null) return {}
    const parsed = JSON.parse(raw) as Record<string, { widths?: Record<string, number> }>
    return parsed[pageId]?.widths ?? {}
  }

  function pageState(pageId: string): Record<string, unknown> | undefined {
    const raw = localStorage.getItem(STORAGE_KEY)
    if (raw === null) return undefined
    const parsed = JSON.parse(raw) as Record<string, Record<string, unknown>>
    return parsed[pageId]
  }

  function headerWidths(wrapper: VueWrapper, tableSelector: string): string[] {
    return wrapper.findAll(`${tableSelector} thead th`)
      .map(th => (th.element as HTMLElement).style.width)
  }

  function cellWidths(row: DOMWrapper<Element>): string[] {
    return row.findAll('td').map(td => (td.element as HTMLElement).style.width)
  }

  function userFixtures(): UserView[] {
    // alice = admin / offline；bob = user / offline；last_login_at 均为 2026-08-21 10:00:00
    return [fakeUser(1, 'alice', 'admin'), fakeUser(2, 'bob')]
  }

  function ipEntry(id: number, ip: string, reason?: string): IpEntryView {
    return {
      id,
      ip,
      sourceType: 'manual',
      created_at: '2026-08-21 10:00:00',
      ...(reason === undefined ? {} : { reason }),
      removePending: false,
    }
  }

  function historyFixtures(): LoginHistoryEntry[] {
    return [
      {
        id: 1,
        username: 'alice',
        ip: '1.2.3.4',
        success: true,
        created_at: '2026-08-21 10:00:00',
        user_agent: 'Mozilla/5.0 (Windows NT 10.0; Win64; x64) Chrome/120.0.0.0',
      },
      {
        id: 2,
        username: 'bob',
        ip: '1.2.3.5',
        success: false,
        reason: 'invalid_credentials',
        created_at: '2026-08-21 10:01:00',
      },
    ]
  }

  it('用户表：默认自适应宽度 + 手柄语义按 8px/13px 估算公式手算；固定操作列 160 无手柄', async () => {
    const store = useUserManagementStore()
    store.users = userFixtures()
    const w = mountView()
    await flushPromises()

    // 新口径：显式 minWidth 是唯一最小宽来源，列类型不参与宽度
    // username（显式 minWidth 200）：表头「用户名」=3×13=39；alice@x.com=11×8=88 + 头像占位前缀 60 = 148 < 200
    //   → 200+20=220（占位前缀 `◉◉◉◉ ` 覆盖 24px 头像 + 12px gap，避免文本被头像挤裁而漏判截断）
    // display_name：表头「显示名称」=4×13=52；alice=5×8=40 → 52+20=72
    // role（显式 minWidth 80）：管理员=3×13=39 / 普通用户=4×13=52 → 80+20=100
    // status（显式 minWidth 64）：离线=2×13=26 → 64+20=84
    // last_login：表头「最后登录」=4×13=52；2026-08-21 10:00:00=19×8=152 → 152+20=172；actions 固定 160
    const expected = ['220px', '72px', '100px', '84px', '172px', '160px']
    expect(headerWidths(w, '.um-users-table')).toEqual(expected)
    const rows = w.findAll('.um-users-table tbody tr')
    expect(rows).toHaveLength(2)
    expect(cellWidths(rows[0]!)).toEqual(expected)
    expect(cellWidths(rows[1]!)).toEqual(expected)

    const handles: Array<[string, string, number]> = [
      ['username', '用户名', 220],
      ['display_name', '显示名称', 72],
      ['role', '角色', 100],
      ['status', '状态', 84],
      ['last_login', '最后登录', 172],
    ]
    for (const [key, label, width] of handles) {
      const handle = w.find(`[data-test="um-users-resize-${key}"]`)
      expect(handle.exists(), `缺少手柄 ${key}`).toBe(true)
      expect(handle.attributes('role')).toBe('separator')
      expect(handle.attributes('aria-label')).toBe(`调整 ${label} 列宽，双击恢复自动列宽`)
      expect(handle.attributes('aria-valuenow')).toBe(String(width))
    }
    // 固定宽操作列 160 无手柄
    const actionsTh = w.findAll('.um-users-table thead th')[5]!
    expect((actionsTh.element as HTMLElement).style.width).toBe('160px')
    expect(actionsTh.find('[role="separator"]').exists()).toBe(false)
    expect(w.find('[data-test="um-users-resize-actions"]').exists()).toBe(false)
    w.unmount()
  })

  it('用户表：超 640 封顶 + 截断 title 全文 + TableTextCell 内层 max-width 620；未截断格无 title', async () => {
    const store = useUserManagementStore()
    store.users = [
      {
        ...fakeUser(1, 'alice', 'admin'),
        display_name: LONG_TEXT,
        email: `${LONG_TEXT}@x.com`,
      },
      fakeUser(2, 'bob'),
    ]
    const w = mountView()
    await flushPromises()

    // username：表头「用户名」=39；email=96×8=768 > 616 → 自适应封顶 640；title 为两行以空格连接
    expect(headerWidths(w, '.um-users-table')[0]).toBe('640px')
    // display_name：90×8=720 > 616 → 自适应封顶 640；截断时 td 挂 title 全文
    expect(headerWidths(w, '.um-users-table')[1]).toBe('640px')
    const rows = w.findAll('.um-users-table tbody tr')
    const longRow = rows[0]!
    const usernameCell = longRow.findAll('td')[0]!
    expect((usernameCell.element as HTMLElement).style.width).toBe('640px')
    expect(usernameCell.attributes('title')).toBe(`alice ${LONG_TEXT}@x.com`)
    expect((usernameCell.find('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe('620px')
    const longCell = longRow.findAll('td')[1]!
    expect((longCell.element as HTMLElement).style.width).toBe('640px')
    expect(longCell.attributes('title')).toBe(LONG_TEXT)
    expect((longCell.find('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe('620px')
    // 短值不截断 → 不挂 title（last_login 152 恰好 = 172-20，严格不大于 → 不截断）
    const shortRow = rows[1]!
    expect(shortRow.findAll('td')[1]!.attributes('title')).toBeUndefined()
    expect(shortRow.findAll('td')[0]!.attributes('title')).toBeUndefined()
    expect(shortRow.findAll('td')[4]!.attributes('title')).toBeUndefined()
    // role / status 为标签列：不包 TableTextCell；username 头像+两行文本包在 TableTextCell 内
    expect(longRow.findAll('td')[2]!.find('.ds-table__cell-text').exists()).toBe(false)
    expect(longRow.findAll('td')[3]!.find('.ds-table__cell-text').exists()).toBe(false)
    expect(usernameCell.find('.ds-table__cell-text .um-user-cell').exists()).toBe(true)
    w.unmount()
  })

  it('用户表：头像占位计入测宽——18 字符用户名 224 不再被头像挤裁；75 字符用户名封顶 640 并挂 title', async () => {
    const store = useUserManagementStore()
    const name18 = 'abcdefghijklmnopqr'
    store.users = [{ ...fakeUser(1, name18), email: 'a@x.com' }]
    const w = mountView()
    await flushPromises()

    // name18：18×8=144 + 头像占位 60 = 204 > minWidth 200 → 204+20=224（真实内容 24+12+144=180 ≤ 204 可用）
    expect(headerWidths(w, '.um-users-table')[0]).toBe('224px')
    expect(w.findAll('.um-users-table tbody tr')[0]!.findAll('td')[0]!.attributes('title')).toBeUndefined()
    w.unmount()

    // name75：75×8=600 + 60 = 660 > 620 → 封顶 640，title 返回真实两行文本（不含占位前缀）
    const name75 = 'u'.repeat(75)
    store.users = [{ ...fakeUser(2, name75), email: 'b@x.com' }]
    const w2 = mountView()
    await flushPromises()
    expect(headerWidths(w2, '.um-users-table')[0]).toBe('640px')
    const longTd = w2.findAll('.um-users-table tbody tr')[0]!.findAll('td')[0]!
    expect(longTd.attributes('title')).toBe(`${name75} b@x.com`)
    expect((longTd.find('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe('620px')
    w2.unmount()
  })

  it('用户表：键盘 ±16 夹 64–1200 落盘 users 页条、重挂载生效、双击清除覆盖回自适应', async () => {
    const store = useUserManagementStore()
    store.users = userFixtures()
    const w = mountView()
    await flushPromises()
    const handle = () => w.find('[data-test="um-users-resize-last_login"]')
    expect(pageWidths(USERS_PAGE)).toEqual({})

    await handle().trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w, '.um-users-table')[4]).toBe('188px')
    expect(cellWidths(w.findAll('.um-users-table tbody tr')[0]!)[4]).toBe('188px')
    expect(handle().attributes('aria-valuenow')).toBe('188')
    expect(pageWidths(USERS_PAGE)).toEqual({ last_login: 188 })
    expect(pageState(USERS_PAGE)).toMatchObject({
      version: 1,
      order: ['username', 'display_name', 'role', 'status', 'last_login', 'actions'],
    })

    await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(headerWidths(w, '.um-users-table')[4]).toBe('172px')
    for (let i = 0; i < 10; i += 1) await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(headerWidths(w, '.um-users-table')[4]).toBe('64px')
    for (let i = 0; i < 80; i += 1) await handle().trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w, '.um-users-table')[4]).toBe('1200px')

    await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(pageWidths(USERS_PAGE)).toEqual({ last_login: 1184 })
    w.unmount()
    const w2 = mountView()
    await flushPromises()
    expect(headerWidths(w2, '.um-users-table')[4]).toBe('1184px')
    expect(w2.find('[data-test="um-users-resize-last_login"]').attributes('aria-valuenow')).toBe('1184')

    await w2.find('[data-test="um-users-resize-last_login"]').trigger('dblclick')
    expect(headerWidths(w2, '.um-users-table')[4]).toBe('172px')
    expect(pageWidths(USERS_PAGE)).toEqual({})
    expect(w2.find('[data-test="um-users-resize-last_login"]').attributes('aria-valuenow')).toBe('172')
    w2.unmount()
  })

  it('黑名单：默认自适应宽度 + 手柄语义手算；固定操作列 80 无手柄', async () => {
    const store = useUserManagementStore()
    store.blacklist = [ipEntry(1, '192.168.1.10', '批量导入')]
    const w = mountView()
    await flushPromises()

    // 新口径：显式 minWidth 是唯一最小宽来源，列类型不参与宽度
    // ip：表头「IP 地址」=8+8+8+13+13=50；192.168.1.10=12×8=96 → 96+20=116
    // source（显式 minWidth 64）：表头「添加方式」=4×13=52；手动=2×13=26 → 64+20=84
    // reason：表头「备注」=2×13=26；批量导入=4×13=52 → 52+20=72
    // created_at：表头「添加时间」=4×13=52；2026-08-21 10:00:00=19×8=152 → 152+20=172
    // actions 固定 80
    const expected = ['116px', '84px', '72px', '172px', '80px']
    expect(headerWidths(w, '.um-ip-table')).toEqual(expected)
    expect(cellWidths(w.findAll('.um-ip-table tbody tr')[0]!)).toEqual(expected)

    const handles: Array<[string, string, number]> = [
      ['ip', 'IP 地址', 116],
      ['source', '添加方式', 84],
      ['reason', '备注', 72],
      ['created_at', '添加时间', 172],
    ]
    for (const [key, label, width] of handles) {
      const handle = w.find(`[data-test="um-blacklist-resize-${key}"]`)
      expect(handle.exists(), `缺少手柄 ${key}`).toBe(true)
      expect(handle.attributes('role')).toBe('separator')
      expect(handle.attributes('aria-label')).toBe(`调整 ${label} 列宽，双击恢复自动列宽`)
      expect(handle.attributes('aria-valuenow')).toBe(String(width))
    }
    const actionsTh = w.findAll('.um-ip-table thead th')[4]!
    expect((actionsTh.element as HTMLElement).style.width).toBe('80px')
    expect(actionsTh.find('[role="separator"]').exists()).toBe(false)
    expect(w.find('[data-test="um-blacklist-resize-actions"]').exists()).toBe(false)
    w.unmount()
  })

  it('白名单：点击白名单 tab 后渲染并可调宽；blacklist / whitelist pageId 独立不串台', async () => {
    const store = useUserManagementStore()
    store.blacklist = [ipEntry(1, '192.168.1.10', '批量导入')]
    store.whitelist = [ipEntry(2, '10.0.0.8', '办公网')]
    const w = mountView()
    await flushPromises()

    await w.find('[data-test="um-blacklist-resize-ip"]').trigger('keydown', { key: 'ArrowRight' })
    expect(pageWidths(BLACKLIST_PAGE)).toEqual({ ip: 132 })
    expect(pageWidths(WHITELIST_PAGE)).toEqual({})

    // #1378：页签迁到共享 Tabs（角色组 + aria-pressed），计数徽标统一 .ds-tab__count
    const tabsRoot = w.find('.um-tabs')
    expect(tabsRoot.attributes('role')).toBe('group')
    expect(tabsRoot.attributes('aria-label')).toBe('IP 名单')
    expect(tabsRoot.findAll('.ds-tab__count')).toHaveLength(2)
    expect(tabsRoot.find('.ds-tab.is-active').text()).toContain('黑名单')

    const whiteTab = w.findAll('button.ds-tab').find(b => b.text().includes('白名单'))!
    await whiteTab.trigger('click')
    await w.vm.$nextTick()

    // 白名单默认宽度不受黑名单覆盖影响：ip(10.0.0.8=64→84) / source(84) / reason(办公网 39+20=59 夹到 64) /
    // created_at 172 / actions 80
    const expected = ['84px', '84px', '64px', '172px', '80px']
    expect(headerWidths(w, '.um-ip-table')).toEqual(expected)
    expect(cellWidths(w.findAll('.um-ip-table tbody tr')[0]!)).toEqual(expected)
    expect(w.find('[data-test="um-whitelist-resize-ip"]').attributes('aria-valuenow')).toBe('84')
    expect(w.find('[data-test="um-blacklist-resize-ip"]').exists()).toBe(false)
    expect(w.find('[data-test="um-whitelist-resize-actions"]').exists()).toBe(false)

    await w.find('[data-test="um-whitelist-resize-reason"]').trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w, '.um-ip-table')[2]).toBe('80px')
    expect(pageWidths(WHITELIST_PAGE)).toEqual({ reason: 80 })
    expect(pageWidths(BLACKLIST_PAGE)).toEqual({ ip: 132 })
    expect(pageState(WHITELIST_PAGE)).toMatchObject({
      version: 1,
      order: ['ip', 'source', 'reason', 'created_at', 'actions'],
      widths: { reason: 80 },
    })
    w.unmount()
  })

  it('黑名单：超 640 封顶 + title 全文 + TableTextCell 内层 max-width 620；短值无 title', async () => {
    const store = useUserManagementStore()
    store.blacklist = [
      ipEntry(1, '192.168.1.10', LONG_TEXT),
      ipEntry(2, '192.168.1.11', '短备注'),
    ]
    const w = mountView()
    await flushPromises()

    // reason：90×8=720 > 616 → 640；title 全文
    expect(headerWidths(w, '.um-ip-table')[2]).toBe('640px')
    const rows = w.findAll('.um-ip-table tbody tr')
    const longReason = rows[0]!.findAll('td')[2]!
    expect((longReason.element as HTMLElement).style.width).toBe('640px')
    expect(longReason.attributes('title')).toBe(LONG_TEXT)
    expect((longReason.find('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe('620px')
    // 短值不截断 → 无 title
    expect(rows[1]!.findAll('td')[2]!.attributes('title')).toBeUndefined()
    expect(rows[0]!.findAll('td')[0]!.attributes('title')).toBeUndefined()
    expect(longReason.find('.ds-table__cell-text').exists()).toBe(true)
    w.unmount()
  })

  it('黑名单：IPv6 地址按 15px 等宽字体测宽：默认宽 332 不截断，收窄覆盖后 title 全文', async () => {
    const store = useUserManagementStore()
    const ipv6 = '2001:0db8:85a3:0000:0000:8a2e:0370:7334'
    store.blacklist = [
      ipEntry(1, ipv6, '机房'),
      ipEntry(2, '10.0.0.8', '办公网'),
    ]
    const w = mountView()
    await flushPromises()

    // ip（minWidth 0）：表头 50；IPv6 39×8=312 → 312+20=332；等宽字体在真实浏览器按同字体测宽后同样贴合
    expect(headerWidths(w, '.um-ip-table')[0]).toBe('332px')
    const rows = w.findAll('.um-ip-table tbody tr')
    const ipCell = () => rows[0]!.findAll('td')[0]!
    // 默认宽 332，可用 312 = 文本宽（严格不大于）→ 不挂 title；短 IP 也不挂
    expect(ipCell().attributes('title')).toBeUndefined()
    expect(rows[1]!.findAll('td')[0]!.attributes('title')).toBeUndefined()
    // 收窄覆盖（332-9×16=188，可用 168 < 312）后挂 IPv6 全文 title
    for (let i = 0; i < 9; i += 1) {
      await w.find('[data-test="um-blacklist-resize-ip"]').trigger('keydown', { key: 'ArrowLeft' })
    }
    expect(headerWidths(w, '.um-ip-table')[0]).toBe('188px')
    expect(ipCell().attributes('title')).toBe(ipv6)
    w.unmount()
  })

  it('白名单：超 640 封顶 + title 全文（共享列定义）', async () => {
    const store = useUserManagementStore()
    store.whitelist = [ipEntry(2, '10.0.0.8', LONG_TEXT)]
    const w = mountView()
    await flushPromises()
    await w.findAll('button.ds-tab').find(b => b.text().includes('白名单'))!.trigger('click')
    await w.vm.$nextTick()

    expect(headerWidths(w, '.um-ip-table')[2]).toBe('640px')
    const reason = w.findAll('.um-ip-table tbody tr')[0]!.findAll('td')[2]!
    expect(reason.attributes('title')).toBe(LONG_TEXT)
    expect((reason.find('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe('620px')
    w.unmount()
  })

  it('黑白名单：键盘 ±16 夹 64–1200 落盘各自页条、重挂载生效、双击清除覆盖', async () => {
    const store = useUserManagementStore()
    store.blacklist = [ipEntry(1, '192.168.1.10', '批量导入')]
    store.whitelist = [ipEntry(2, '10.0.0.8', '办公网')]
    const w = mountView()
    await flushPromises()
    const blackHandle = () => w.find('[data-test="um-blacklist-resize-ip"]')
    expect(pageWidths(BLACKLIST_PAGE)).toEqual({})

    await blackHandle().trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w, '.um-ip-table')[0]).toBe('132px')
    expect(blackHandle().attributes('aria-valuenow')).toBe('132')
    expect(pageWidths(BLACKLIST_PAGE)).toEqual({ ip: 132 })
    expect(pageState(BLACKLIST_PAGE)).toMatchObject({
      version: 1,
      order: ['ip', 'source', 'reason', 'created_at', 'actions'],
    })
    await blackHandle().trigger('keydown', { key: 'ArrowLeft' })
    expect(headerWidths(w, '.um-ip-table')[0]).toBe('116px')
    for (let i = 0; i < 10; i += 1) await blackHandle().trigger('keydown', { key: 'ArrowLeft' })
    expect(headerWidths(w, '.um-ip-table')[0]).toBe('64px')
    for (let i = 0; i < 80; i += 1) await blackHandle().trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w, '.um-ip-table')[0]).toBe('1200px')
    await blackHandle().trigger('keydown', { key: 'ArrowLeft' })
    expect(pageWidths(BLACKLIST_PAGE)).toEqual({ ip: 1184 })
    w.unmount()

    const w2 = mountView()
    await flushPromises()
    expect(headerWidths(w2, '.um-ip-table')[0]).toBe('1184px')
    expect(w2.find('[data-test="um-blacklist-resize-ip"]').attributes('aria-valuenow')).toBe('1184')
    await w2.find('[data-test="um-blacklist-resize-ip"]').trigger('dblclick')
    expect(headerWidths(w2, '.um-ip-table')[0]).toBe('116px')
    expect(pageWidths(BLACKLIST_PAGE)).toEqual({})
    w2.unmount()

    // 白名单独立页条：同一操作互不影响
    const w3 = mountView()
    await flushPromises()
    await w3.findAll('button.ds-tab').find(b => b.text().includes('白名单'))!.trigger('click')
    await w3.vm.$nextTick()
    const whiteHandle = () => w3.find('[data-test="um-whitelist-resize-reason"]')
    await whiteHandle().trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w3, '.um-ip-table')[2]).toBe('80px')
    expect(pageWidths(WHITELIST_PAGE)).toEqual({ reason: 80 })
    expect(pageWidths(BLACKLIST_PAGE)).toEqual({})
    for (let i = 0; i < 10; i += 1) await whiteHandle().trigger('keydown', { key: 'ArrowLeft' })
    expect(headerWidths(w3, '.um-ip-table')[2]).toBe('64px')
    for (let i = 0; i < 80; i += 1) await whiteHandle().trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w3, '.um-ip-table')[2]).toBe('1200px')
    await whiteHandle().trigger('keydown', { key: 'ArrowLeft' })
    expect(pageWidths(WHITELIST_PAGE)).toEqual({ reason: 1184 })
    w3.unmount()

    const w4 = mountView()
    await flushPromises()
    await w4.findAll('button.ds-tab').find(b => b.text().includes('白名单'))!.trigger('click')
    await w4.vm.$nextTick()
    expect(headerWidths(w4, '.um-ip-table')[2]).toBe('1184px')
    await w4.find('[data-test="um-whitelist-resize-reason"]').trigger('dblclick')
    expect(headerWidths(w4, '.um-ip-table')[2]).toBe('64px')
    expect(pageWidths(WHITELIST_PAGE)).toEqual({})
    w4.unmount()
  })

  it('登录历史：默认宽度与 6 列全可调手柄手算一致（含设备解析与失败原因映射）', async () => {
    const store = useUserManagementStore()
    store.loginHistory = historyFixtures()
    const w = mountView()
    await flushPromises()

    // 新口径：显式 minWidth 是唯一最小宽来源，列类型不参与宽度
    // user（显式 minWidth 140）：表头「用户」=2×13=26；alice=5×8=40 + 头像占位前缀 60
    //   = 100 < 140 → 140+20=160（前缀覆盖 32px 基础 .ds-avatar + 10px .um-avatar margin）
    // time：2026-08-21 10:00:00=19×8=152 → 152+20=172
    // ip：表头「IP 地址」=50；1.2.3.4=7×8=56 → 56+20=76
    // device：表头「设备 / 浏览器」=2×13+3×8+3×13=89；Chrome / Windows 10/11=22×8=176 → 176+20=196
    // status（显式 minWidth 64）：成功 / 失败=2×13=26 → 64+20=84
    // reason：表头「失败原因」=4×13=52；用户名或密码错误=8×13=104 → 104+20=124
    const expected = ['160px', '172px', '76px', '196px', '84px', '124px']
    expect(headerWidths(w, '.um-history-table')).toEqual(expected)
    const rows = w.findAll('.um-history-table tbody tr')
    expect(rows).toHaveLength(2)
    expect(cellWidths(rows[0]!)).toEqual(expected)
    expect(cellWidths(rows[1]!)).toEqual(expected)

    const handles: Array<[string, string, number]> = [
      ['user', '用户', 160],
      ['time', '时间', 172],
      ['ip', 'IP 地址', 76],
      ['device', '设备 / 浏览器', 196],
      ['status', '状态', 84],
      ['reason', '失败原因', 124],
    ]
    for (const [key, label, width] of handles) {
      const handle = w.find(`[data-test="um-history-resize-${key}"]`)
      expect(handle.exists(), `缺少手柄 ${key}`).toBe(true)
      expect(handle.attributes('role')).toBe('separator')
      expect(handle.attributes('aria-label')).toBe(`调整 ${label} 列宽，双击恢复自动列宽`)
      expect(handle.attributes('aria-valuenow')).toBe(String(width))
    }
    // 既有内容映射不回归：失败原因中文映射 / 状态标签
    expect(rows[1]!.text()).toContain('用户名或密码错误')
    expect(rows[0]!.text()).toContain('成功')
    expect(rows[1]!.text()).toContain('失败')
    w.unmount()
  })

  it('登录历史：键盘 ±16 夹 64–1200 落盘 history 页条、重挂载生效、双击清除覆盖', async () => {
    const store = useUserManagementStore()
    store.loginHistory = historyFixtures()
    const w = mountView()
    await flushPromises()
    const handle = () => w.find('[data-test="um-history-resize-user"]')
    expect(pageWidths(HISTORY_PAGE)).toEqual({})

    await handle().trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w, '.um-history-table')[0]).toBe('176px')
    expect(cellWidths(w.findAll('.um-history-table tbody tr')[0]!)[0]).toBe('176px')
    expect(handle().attributes('aria-valuenow')).toBe('176')
    expect(pageWidths(HISTORY_PAGE)).toEqual({ user: 176 })
    expect(pageState(HISTORY_PAGE)).toMatchObject({
      version: 1,
      order: ['user', 'time', 'ip', 'device', 'status', 'reason'],
    })

    await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(headerWidths(w, '.um-history-table')[0]).toBe('160px')
    for (let i = 0; i < 10; i += 1) await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(headerWidths(w, '.um-history-table')[0]).toBe('64px')
    for (let i = 0; i < 80; i += 1) await handle().trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(w, '.um-history-table')[0]).toBe('1200px')
    await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(pageWidths(HISTORY_PAGE)).toEqual({ user: 1184 })
    w.unmount()

    const w2 = mountView()
    await flushPromises()
    expect(headerWidths(w2, '.um-history-table')[0]).toBe('1184px')
    expect(w2.find('[data-test="um-history-resize-user"]').attributes('aria-valuenow')).toBe('1184')
    await w2.find('[data-test="um-history-resize-user"]').trigger('dblclick')
    expect(headerWidths(w2, '.um-history-table')[0]).toBe('160px')
    expect(pageWidths(HISTORY_PAGE)).toEqual({})
    expect(w2.find('[data-test="um-history-resize-user"]').attributes('aria-valuenow')).toBe('160')
    w2.unmount()
  })

  it('登录历史：超 640 封顶 + title 全文 + TableTextCell 内层 max-width 620；成功行空原因无 title', async () => {
    const store = useUserManagementStore()
    store.loginHistory = [
      ...historyFixtures(),
      {
        id: 3,
        username: 'carol',
        ip: '1.2.3.6',
        success: false,
        reason: LONG_TEXT,
        created_at: '2026-08-21 10:02:00',
      },
    ]
    const w = mountView()
    await flushPromises()

    // reason：未知 reason 原样回退 → 90×8=720 > 616 → 640；title 全文
    expect(headerWidths(w, '.um-history-table')[5]).toBe('640px')
    const rows = w.findAll('.um-history-table tbody tr')
    const longReason = rows[2]!.findAll('td')[5]!
    expect((longReason.element as HTMLElement).style.width).toBe('640px')
    expect(longReason.attributes('title')).toBe(LONG_TEXT)
    expect((longReason.find('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe('620px')
    // 成功行原因空字符串 / 短失败原因：不截断且无 title
    expect(rows[0]!.findAll('td')[5]!.attributes('title')).toBeUndefined()
    expect(rows[1]!.findAll('td')[5]!.attributes('title')).toBeUndefined()
    // 短值列无 title
    expect(rows[0]!.findAll('td')[0]!.attributes('title')).toBeUndefined()
    expect(rows[0]!.findAll('td')[3]!.attributes('title')).toBeUndefined()
    w.unmount()
  })

  it('登录历史：头像占位计入测宽——12 字符用户名 176（不再被头像挤裁），58 字符用户名 544 不截断', async () => {
    const store = useUserManagementStore()
    const name12 = 'abcdefghijkl'
    const name58 = 'u'.repeat(58)
    store.loginHistory = [
      { id: 1, username: name12, ip: '1.2.3.4', success: true, created_at: '2026-08-21 10:00:00' },
      { id: 2, username: name58, ip: '1.2.3.5', success: true, created_at: '2026-08-21 10:01:00' },
    ]
    const w = mountView()
    await flushPromises()

    // name58：58×8=464 + 头像占位 60 = 524 > 显式 minWidth 140 → 524+20=544；
    // 可用 524 = 测量宽（严格不大于）→ 不挂 title；真实内容 32+10+464=506 ≤ 524
    expect(headerWidths(w, '.um-history-table')[0]).toBe('544px')
    const rows = w.findAll('.um-history-table tbody tr')
    expect(rows[1]!.findAll('td')[0]!.attributes('title')).toBeUndefined()
    // name12：12×8=96 + 60 = 156 > 显式 minWidth 140 → 156+20=176（content 驱动不再被最小宽 140 压住）
    store.loginHistory = [
      { id: 1, username: name12, ip: '1.2.3.4', success: true, created_at: '2026-08-21 10:00:00' },
    ]
    const w2 = mountView()
    await flushPromises()
    expect(headerWidths(w2, '.um-history-table')[0]).toBe('176px')
    expect(w2.findAll('.um-history-table tbody tr')[0]!.findAll('td')[0]!.attributes('title')).toBeUndefined()
    w.unmount()
    w2.unmount()
  })

  it('既有交互回归：搜索过滤后仍按过滤结果渲染、删除用户确认流程仍可用', async () => {
    const store = useUserManagementStore()
    store.users = userFixtures()
    const removeSpy = vi.spyOn(usersApi, 'remove').mockResolvedValue(undefined)
    const w = mountView()
    await flushPromises()

    const search = w.find('input[placeholder*="搜索用户名"]')
    await search.setValue('bob')
    await w.vm.$nextTick()
    const filteredRows = w.findAll('.um-users-table tbody tr')
    expect(filteredRows).toHaveLength(1)
    expect(filteredRows[0]!.text()).toContain('bob')
    expect(filteredRows[0]!.text()).not.toContain('alice')
    // 过滤后的行仍带列宽（含固定操作列 160）
    expect(cellWidths(filteredRows[0]!)).toEqual(['220px', '72px', '100px', '84px', '172px', '160px'])

    // 清空搜索后走删除确认流程
    await search.setValue('')
    await w.vm.$nextTick()
    const allRows = w.findAll('.um-users-table tbody tr')
    expect(allRows).toHaveLength(2)
    const deleteBtn = allRows[1]!.findAll('button')
      .find(b => b.attributes('title') === '删除用户 bob')!
    expect(deleteBtn, '缺少删除 bob 按钮').toBeTruthy()
    await deleteBtn.trigger('click')
    await w.vm.$nextTick()
    const modal = w.find('.modal-stub')
    expect(modal.exists()).toBe(true)
    expect(modal.text()).toContain('确认删除用户')
    expect(modal.text()).toContain('bob')
    const confirm = w.findAll('button').find(b => b.text() === '删除')!
    await confirm.trigger('click')
    await flushPromises()
    expect(removeSpy).toHaveBeenCalledWith(2)
    expect(store.users.map(u => u.username)).toEqual(['alice'])
    expect(w.findAll('.um-users-table tbody tr')).toHaveLength(1)
    expect(w.findAll('.um-users-table tbody tr')[0]!.text()).toContain('alice')
    w.unmount()
  })
})

// ===== #1235：断线重连后的数据面恢复（ADR 0096 决策 1 / 契约 webui-ws §5 第 26 条）=====
describe('UserManagementView（#1235 重连数据面恢复）', () => {
  it('mount 后 runDataRecovery 重拉访问控制端点并刷新用户展示', async () => {
    setActivePinia(createPinia())
    vi.spyOn(usersApi, 'list').mockResolvedValue({
      users: [fakeUser(1, 'alice')],
      total: 1,
    })
    vi.spyOn(securityApi, 'getConfig').mockResolvedValue({
      login_lockout_enabled: false,
      access_mode: 'auto',
      max_failed_attempts: 5,
      lockout_duration_sec: 1800,
    })
    vi.spyOn(securityApi, 'listBlacklist').mockResolvedValue([])
    vi.spyOn(securityApi, 'listWhitelist').mockResolvedValue([])
    vi.spyOn(securityApi, 'loginHistory').mockResolvedValue({ entries: [], total: 0 })

    const w = mount(UserManagementView, { global: { stubs: sharedStubs } })
    await flushPromises()
    expect(usersApi.list).toHaveBeenCalledTimes(1)
    expect(w.text()).toContain('alice')

    vi.mocked(usersApi.list).mockResolvedValue({
      users: [fakeUser(2, 'bob')],
      total: 1,
    })
    await runDataRecovery()
    await flushPromises()

    expect(usersApi.list).toHaveBeenCalledTimes(2)
    expect(w.text()).toContain('bob')
    w.unmount()
  })
})
