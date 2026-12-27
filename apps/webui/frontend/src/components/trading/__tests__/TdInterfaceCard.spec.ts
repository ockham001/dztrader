import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import { mount, flushPromises, type VueWrapper } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import TdInterfaceCard from '../TdInterfaceCard.vue'
import {
  useTdAccountsStore,
  tdAccountsPending,
  tdGatewayPending,
} from '@/stores/tdAccounts'
import { useAuthStore } from '@/stores/auth'
import { useProcessStore } from '@/stores/process'
import { useProgressStore } from '@/stores/progress'
import { useToastStore } from '@/stores/toast'
import { tdApi } from '@/api/td'
import { tdGatewaysApi } from '@/api/tdGateways'
import { nonStrategyConfig } from '@/test-utils/processConfig'
import type { ProcessState, TdStatusPayload } from '@/types/api'

type TdAccountsStoreView = ReturnType<typeof useTdAccountsStore>

vi.mock('@/api/td', () => ({
  tdApi: {
    listAccounts: vi.fn(),
    addAccount: vi.fn(),
    updateAccount: vi.fn(),
    removeAccount: vi.fn(),
    loginAccount: vi.fn(),
    logoutAccount: vi.fn(),
    changeAccountPassword: vi.fn(),
    submitTransfer: vi.fn(),
  },
}))

vi.mock('@/api/tdGateways', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/api/tdGateways')>()
  return {
    ...actual,
    tdGatewaysApi: {
      listAvailable: vi.fn(),
      start: vi.fn(),
      stop: vi.fn(),
      remove: vi.fn(),
      // #524：卡片挂载即拉排程基线（auto-login 端点）
      getAutoLogin: vi.fn().mockResolvedValue({
        enabled: true,
        schedules: [],
        source: 'unavailable',
      }),
      setAutoLogin: vi.fn(),
    },
  }
})

/**
 * 交易接口卡片（#439 / ADR 0053；契约 rest §2.10/§4）。
 *
 * 固定这些页面级契约事实：
 * - 卡片头 = 显示名 + 进程名 + 进程状态；账户表无「交易网关」列（归属由卡片决定）；
 * - 接口非 Running：显示「启动进程」，账户写按钮禁用并给原因（ADR 0053 不得删除重加）；
 * - 删除接口：有账户时按钮**仍可点**，点击开说明弹窗（账户名称 + ID + 解决路径，可跳转到
 *   卡片内对应账户行）；无账户时二次确认（停止进程 + 移除启动配置 + 不可撤销），确认才发
 *   DELETE；服务端 409 `gateway_has_accounts`（镜像过期）复用同一说明弹窗；
 * - 非 admin：接口级按钮不渲染，账户写按钮禁用并给原因；
 * - 账户表单不再选网关（gateway 由卡片传入）。
 */
const stubs = {
  Icon: { props: ['name', 'size'], template: '<span class="icon" :data-icon="name" />' },
  // 若账户表单重新引入网关下拉，Dropdown 会以 .dropdown-stub 出现，使「无网关下拉」断言有效
  Dropdown: { template: '<div class="dropdown-stub" />' },
  Modal: {
    props: ['open', 'title'],
    template: '<div v-if="open" class="modal-stub" :data-title="title"><slot /><div class="modal-footer-stub"><slot name="footer" /></div></div>',
  },
}

function loginAsAdmin(): void {
  useAuthStore().user = {
    id: 1, username: 'admin', display_name: 'Admin', email: 'a@x.com',
    role: 'admin', status: 'online', created_at: '2026-08-01',
  }
}

function loginAsUser(): void {
  useAuthStore().user = {
    id: 2, username: 'bob', display_name: 'Bob', email: 'b@x.com',
    role: 'user', status: 'online', created_at: '2026-08-01',
  }
}

interface PrepareOptions {
  running?: boolean
  state?: ProcessState
  accounts?: string[]
  /** 账户展示名（account_id → account_name；写入注册表条目，ADR 0056） */
  accountNames?: Record<string, string>
  /** 额外注册表条目（用于唯一性冲突/跨网关场景） */
  registryAccounts?: { account_id: string; account_name?: string; gateway: string }[]
}

/** 登记一个 dztd_* 进程 + 账户注册表，返回 store（卡片数据由 store.interfaces 派生） */
async function prepare(options: PrepareOptions = {}): Promise<TdAccountsStoreView> {
  const running = options.running ?? true
  const process = useProcessStore()
  process.applyProcessConfig({
    dztd_ctp: nonStrategyConfig({ display_name: 'CTP 交易接口' }),
  })
  process.applyProcessStatus({
    name: 'dztd_ctp',
    state: options.state ?? (running ? 'Running' : 'Stopped'),
    pid: running ? 100 : 0,
  })
  vi.mocked(tdApi.listAccounts).mockResolvedValue({
    available: true,
    accounts: [
      ...(options.accounts ?? ['account_001']).map(accountId => ({
        account_id: accountId,
        account_name: options.accountNames?.[accountId] ?? '',
        gateway: 'dztd_ctp',
        enabled: true,
      })),
      ...(options.registryAccounts ?? []).map(entry => ({
        enabled: true, account_name: '', ...entry,
      })),
    ],
  })
  const store = useTdAccountsStore()
  await store.init()
  return store
}

function mountCard(store: TdAccountsStoreView) {
  const wrapper = mount(TdInterfaceCard, {
    props: { tdInterface: store.interfaces[0] },
    global: { stubs },
  })
  return { wrapper, store }
}

describe('TdInterfaceCard · 渲染（ADR 0053 / 契约 rest §4）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    tdAccountsPending.__resetForTests()
    tdGatewayPending.__resetForTests()
    loginAsAdmin()
  })

  afterEach(() => {
    useTdAccountsStore().dispose()
  })

  it('头部渲染显示名 / 进程名 / 进程状态；账户表无「交易网关」列', async () => {
    const store = await prepare()
    const { wrapper } = mountCard(store)

    expect(wrapper.find('[data-test="td-interface-name"]').text()).toBe('CTP 交易接口')
    expect(wrapper.find('[data-test="td-interface-process"]').text()).toBe('dztd_ctp')
    expect(wrapper.find('[data-test="td-interface-state"]').text()).toContain('运行中')
    expect(wrapper.find('[data-test="td-interface-account-count"]').text()).toContain('账户 1')
    expect(wrapper.find('[data-test="td-account-row-account_001"]').exists()).toBe(true)

    const headers = wrapper.findAll('th').map(th => th.text())
    // #509：7 → 6 列，「连接状态」与「进度」合并为单一「状态」列（StatusIndicator）
    expect(headers).toEqual(['账户名称', '启用', '状态', '交易日', '登录时间', '操作'])
    // 账户归属由卡片决定，表格不再有「交易网关」列
    expect(headers).not.toContain('交易网关')
  })

  it('账户表主显展示名、account_id 作副行小字；无名字时回落 id 且不重复副行（ADR 0056/#470 AC2/AC3）', async () => {
    const store = await prepare({
      accounts: ['account_001', 'account_002'],
      accountNames: { account_001: '我的主账户' },
    })
    const { wrapper } = mountCard(store)

    const row = wrapper.find('[data-test="td-account-row-account_001"]')
    expect(row.find('[data-test="td-account-name"]').text()).toBe('我的主账户')
    expect(row.find('[data-test="td-account-id"]').text()).toBe('account_001')
    // 用户可见文案（aria/title）用展示名，测试钩子（data-test）保留 account_id
    expect(row.find('[data-test="td-edit-account_001"]').attributes('aria-label')).toBe('编辑账户 我的主账户')
    expect(row.find('[data-test="td-login-account_001"]').attributes('aria-label')).toBe('登录账户 我的主账户')

    // 另一个无名字的账户：主显 = id，且不再渲染重复的副行
    const second = wrapper.find('[data-test="td-account-row-account_002"]')
    expect(second.find('[data-test="td-account-name"]').text()).toBe('account_002')
    expect(second.find('[data-test="td-account-id"]').exists()).toBe(false)
  })

  it('改名经 td_rtn_config 到达后表格立即显示新名字（不缓存名字副本，ADR 0056 决策 9）', async () => {
    const store = await prepare()
    store.applyTdConfig('dztd_ctp', {
      qry_min_interval_ms: 1100,
      accounts: [{
        account_id: 'account_001',
        account_name: '旧名字',
        enabled: true,
        ext: { broker_id: '9999', password: '****' },
      }],
      ext: {},
    })
    const { wrapper } = mountCard(store)
    expect(wrapper.find('[data-test="td-account-name"]').text()).toBe('旧名字')

    // 改名不广播 data_changed（契约 webui-ws §2.3 只覆盖账户集合增减），
    // 生效信号是配置帧本身——解析层按 id 现查，因此同一行直接变新名字
    store.applyTdConfig('dztd_ctp', {
      qry_min_interval_ms: 1100,
      accounts: [{
        account_id: 'account_001',
        account_name: '新名字',
        enabled: true,
        ext: { broker_id: '9999', password: '****' },
      }],
      ext: {},
    })
    await flushPromises()
    expect(wrapper.find('[data-test="td-account-name"]').text()).toBe('新名字')
  })

  it('接口可零账户运行：显示卡片内空态提示，不渲染停止运行的表格', async () => {
    const store = await prepare({ accounts: [] })
    const { wrapper } = mountCard(store)

    expect(wrapper.find('[data-test="td-interface-empty"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="td-interface-empty"]').text()).toContain('还没有账户')
    expect(wrapper.find('table').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-card-add-account"]').attributes('disabled')).toBeUndefined()
    // 零账户 → 删除接口可用（走二次确认；有账户时才开说明弹窗）
    expect(wrapper.find('[data-test="td-interface-remove"]').attributes('disabled')).toBeUndefined()
  })

  it('状态列 = StatusIndicator（已登录/未启动）；交易日与登录时间来自 td_rtn_status', async () => {
    const store = await prepare({ accounts: ['account_001', 'account_002'] })
    store.applyTdStatus('account_001', {
      account_id: 'account_001',
      state: 'Ready',
      date: '20260808',
      login_time: '2026-08-08 08:45:32',
      progress_desc: 'ready',
      progress_min: 0,
      progress_max: 10,
      progress_current: 10,
      settlement_unconfirmed: false,
      last_error: null,
      ext: {},
    })
    useProgressStore().applyProgress('account_001', { min: 0, max: 10, current: 10, desc: '就绪' })
    const { wrapper } = mountCard(store)

    const ready = wrapper.find('[data-test="td-account-row-account_001"]')
    const readyStatus = ready.find('[data-test="td-account-state"]')
    expect(readyStatus.classes()).toContain('ds-status--done')
    expect(readyStatus.find('.ds-status__text').text()).toBe('已登录')
    // 就绪态不额外占次级行（徽章的「已登录」已经说完了）
    expect(ready.find('[data-test="td-account-status-desc"]').exists()).toBe(false)
    expect(ready.text()).toContain('2026-08-08')
    expect(ready.text()).toContain('2026-08-08 08:45:32')

    // 从未收到状态帧：说「未启动」并说明原因（不用孤立破折号，也不说成「未登录」）
    const unknown = wrapper.find('[data-test="td-account-row-account_002"]')
    const unknownStatus = unknown.find('[data-test="td-account-state"]')
    expect(unknownStatus.classes()).toContain('ds-status--idle')
    expect(unknownStatus.find('.ds-status__text').text()).toBe('未启动')
    expect(unknown.find('[data-test="td-account-status"]').attributes('title'))
      .toBe('尚未收到该账户的状态上报')
    expect(unknown.find('[data-test="td-account-status-desc"]').exists()).toBe(false)
  })

  // ===== 上次失败：持久展示（契约 td-status §2.5 前端义务③）=====
  // 失败停在失败态后 state/progress 都不再变，这一行是用户事后回看的唯一入口。

  it('认证失败停在 3/10：徽章 ds-status--failed，次级行显示 progress.desc +「上次失败」', async () => {
    const store = await prepare({ accounts: ['account_001'] })
    store.applyTdStatus('account_001', {
      account_id: 'account_001',
      state: 'AuthFailed',
      date: '',
      login_time: '',
      progress_desc: '认证失败',
      progress_min: 0,
      progress_max: 10,
      progress_current: 3,
      settlement_unconfirmed: false,
      last_error: {
        code: 'auth_rejected', message: 'CTP:用户认证失败', error_id: 3, timestamp: 1_700_000_000,
      },
      ext: {},
    })
    useProgressStore().applyProgress('account_001', { min: 0, max: 10, current: 3, desc: '认证失败' })
    const { wrapper } = mountCard(store)

    const row = wrapper.find('[data-test="td-account-row-account_001"]')
    // 失败结论由 isFailed 给出：徽章只说「失败」（数值停在 3/10 会被说成「进行中」），
    // 停在哪一段由次级行的 desc 回答
    const status = row.find('[data-test="td-account-state"]')
    expect(status.classes()).toContain('ds-status--failed')
    expect(status.find('.ds-status__text').text()).toBe('失败')
    expect(row.find('[data-test="td-account-status-desc"]').text()).toBe('认证失败')

    const failed = row.find('[data-test="td-last-error-account_001"]')
    expect(failed.exists()).toBe(true)
    // 不复制实现的 toLocaleTimeString 作为 oracle：断言「时间括号」形状（HH:MM:SS）
    expect(failed.text()).toMatch(/^上次失败：CTP:用户认证失败（\d{2}:\d{2}:\d{2}）$/)
    // 展示层不得出现 snake_case 机器码
    expect(row.text()).not.toContain('auth_rejected')
  })

  it('message 为空时按 code 映射中文（不得展示机器码）；timestamp 非法不渲染 1970', async () => {
    const store = await prepare({ accounts: ['account_001'] })
    store.applyTdStatus('account_001', {
      account_id: 'account_001',
      state: 'AuthFailed',
      date: '',
      login_time: '',
      progress_desc: '认证失败',
      progress_min: 0,
      progress_max: 10,
      progress_current: 3,
      settlement_unconfirmed: false,
      last_error: { code: 'auth_timeout', message: '', error_id: 0, timestamp: 0 },
      ext: {},
    })
    const { wrapper } = mountCard(store)

    const failed = wrapper.find('[data-test="td-last-error-account_001"]')
    expect(failed.exists()).toBe(true)
    expect(failed.text()).toBe('上次失败：认证超时（10 秒内未收到响应）')
    expect(failed.text()).not.toContain('auth_timeout')
    expect(failed.text()).not.toContain('1970')
    // 只断言「时间括号后缀」缺席（原因文案自带中文括号，不能整句禁括号）
    expect(failed.text()).not.toMatch(/（\d{2}:\d{2}:\d{2}）$/)
    // 超时无 CTP 错误码 → 不给误导性的 tooltip
    expect(failed.attributes('title')).toBeUndefined()
  })

  it('登录失败停在 5/10：次级行显示「登录失败」（与「登录中」区分）；原因行照常展示', async () => {
    // #495 / ADR 0059 决策 1: 登录失败停在 5/10, 与 LoggingIn 同格 —— 界面必须靠
    // 失败徽章 + state 文案区分「正在登录」与「登录失败」, 不能让用户以为还在等。
    const store = await prepare({ accounts: ['account_001'] })
    store.applyTdStatus('account_001', {
      account_id: 'account_001',
      state: 'LoginFailed',
      date: '',
      login_time: '',
      progress_desc: '登录失败',
      progress_min: 0,
      progress_max: 10,
      progress_current: 5,
      settlement_unconfirmed: false,
      last_error: {
        code: 'login_rejected', message: 'CTP:用户密码错误', error_id: 3, timestamp: 1_700_000_000,
      },
      ext: {},
    })
    useProgressStore().applyProgress('account_001', { min: 0, max: 10, current: 5, desc: '登录失败' })
    const { wrapper } = mountCard(store)

    const row = wrapper.find('[data-test="td-account-row-account_001"]')
    const status = row.find('[data-test="td-account-state"]')
    expect(status.classes()).toContain('ds-status--failed')
    expect(row.find('[data-test="td-account-status-desc"]').text()).toBe('登录失败')
    expect(row.text()).not.toContain('登录中')

    const failed = row.find('[data-test="td-last-error-account_001"]')
    expect(failed.text()).toMatch(/^上次失败：CTP:用户密码错误（\d{2}:\d{2}:\d{2}）$/)
    expect(row.text()).not.toContain('login_rejected')
  })

  it('结算单确认失败停在 7/10：不显示「已登录」；次级行 + 原因行照常展示', async () => {
    // #496 / ADR 0059 决策 1: 结算确认失败停在 7/10, 不再回退 LoggedIn (6) 这个正常中间态
    // —— 此前用户看到「已登录」却下不了单, 分不清是初始化中还是已经失败。
    const store = await prepare({ accounts: ['account_001'] })
    store.applyTdStatus('account_001', {
      account_id: 'account_001',
      state: 'SettlementConfirmFailed',
      date: '20260726',
      login_time: '2026-07-26 09:00:00',
      progress_desc: '结算单确认失败',
      progress_min: 0,
      progress_max: 10,
      progress_current: 7,
      settlement_unconfirmed: false,
      last_error: {
        code: 'settlement_rejected', message: '', error_id: 3, timestamp: 1_700_000_000,
      },
      ext: {},
    })
    useProgressStore().applyProgress('account_001', { min: 0, max: 10, current: 7, desc: '结算单确认失败' })
    const { wrapper } = mountCard(store)

    const row = wrapper.find('[data-test="td-account-row-account_001"]')
    const status = row.find('[data-test="td-account-state"]')
    expect(status.classes()).toContain('ds-status--failed')
    expect(row.find('[data-test="td-account-status-desc"]').text()).toBe('结算单确认失败')
    expect(row.text()).not.toContain('已登录')

    const failed = row.find('[data-test="td-last-error-account_001"]')
    expect(failed.exists()).toBe(true)
    // message 为空 -> 按 code 兜底中文, 绝不展示机器码
    expect(failed.text()).toMatch(/^上次失败：结算单确认被拒（\d{2}:\d{2}:\d{2}）$/)
    expect(row.text()).not.toContain('settlement_rejected')
  })

  it('合约加载失败停在 8/10：不显示「已登录」；次级行 + 原因行照常展示', async () => {
    // #496: 合约加载失败停在 8/10, 同样不再回退 LoggedIn (6)。
    const store = await prepare({ accounts: ['account_001'] })
    store.applyTdStatus('account_001', {
      account_id: 'account_001',
      state: 'InstrumentsLoadFailed',
      date: '20260726',
      login_time: '2026-07-26 09:00:00',
      progress_desc: '合约加载失败',
      progress_min: 0,
      progress_max: 10,
      progress_current: 8,
      settlement_unconfirmed: false,
      last_error: {
        code: 'instruments_rejected', message: '柜台拒绝，错误码 7：CTP:未到合约加载时段',
        error_id: 7, timestamp: 1_700_000_000,
      },
      ext: {},
    })
    useProgressStore().applyProgress('account_001', { min: 0, max: 10, current: 8, desc: '合约加载失败' })
    const { wrapper } = mountCard(store)

    const row = wrapper.find('[data-test="td-account-row-account_001"]')
    const status = row.find('[data-test="td-account-state"]')
    expect(status.classes()).toContain('ds-status--failed')
    expect(row.find('[data-test="td-account-status-desc"]').text()).toBe('合约加载失败')

    const failed = row.find('[data-test="td-last-error-account_001"]')
    expect(failed.exists()).toBe(true)
    expect(failed.text()).toMatch(/^上次失败：柜台拒绝，错误码 7：CTP:未到合约加载时段（\d{2}:\d{2}:\d{2}）$/)
    expect(row.text()).not.toContain('instruments_rejected')
  })

  it('connect_timeout：状态列仍「未登录」中性色，原因说「连接超时」而不是「登录失败」', async () => {
    // ADR 0059 决策 7 的决定性后果: 连接超时不进失败态, 状态字段与「从未发起过登录」相同;
    // 唯一能看出区别的地方是 last_error。若前端把状态说成「登录失败」/「失败」, 就把「从未连上」
    // 误报成「登录被拒」, 用户会去查密码而真正的问题是网络。契约 td-status §2.2 的可观察后果
    // 是「未启动 / 进度 0」+「上次失败：连接超时」。
    const store = await prepare({ accounts: ['account_001'] })
    store.applyTdStatus('account_001', {
      account_id: 'account_001',
      state: 'Idle',
      date: '',
      login_time: '',
      progress_desc: '未启动',
      progress_min: 0,
      progress_max: 10,
      progress_current: 0,
      settlement_unconfirmed: false,
      last_error: { code: 'connect_timeout', message: '', error_id: 0, timestamp: 1_700_000_000 },
      ext: {},
    })
    useProgressStore().applyProgress('account_001', { min: 0, max: 10, current: 0, desc: '未启动' })
    const { wrapper } = mountCard(store)

    const row = wrapper.find('[data-test="td-account-row-account_001"]')
    const status = row.find('[data-test="td-account-state"]')
    expect(status.classes()).toContain('ds-status--idle')
    expect(status.classes()).not.toContain('ds-status--failed')
    expect(row.text()).not.toContain('登录失败')
    expect(row.find('[data-test="td-account-status-desc"]').exists()).toBe(false)
    const failed = row.find('[data-test="td-last-error-account_001"]')
    expect(failed.exists()).toBe(true)
    expect(failed.text()).toMatch(/^上次失败：连接超时（30 秒内未连接上前置）（\d{2}:\d{2}:\d{2}）$/)
    expect(row.text()).not.toContain('connect_timeout')
  })

  it('errorId = -1（无 rsp_info 的哨兵）不给 tooltip（不得渲染成「错误码：-1」）', async () => {
    // 契约 td-status §2.5: 无 rsp_info 时 error_id 记 -1, 语义是「无 CTP 错误码」。
    // JS 里 -1 是真值, 用 truthiness 判断会把哨兵当机器码展示给用户。
    const store = await prepare({ accounts: ['account_001'] })
    store.applyTdStatus('account_001', {
      account_id: 'account_001',
      state: 'LoginFailed',
      date: '',
      login_time: '',
      progress_desc: '登录失败',
      progress_min: 0,
      progress_max: 10,
      progress_current: 5,
      settlement_unconfirmed: false,
      last_error: {
        code: 'login_rejected', message: '柜台未返回错误信息', error_id: -1, timestamp: 1_700_000_000,
      },
      ext: {},
    })
    const { wrapper } = mountCard(store)

    const failed = wrapper.find('[data-test="td-last-error-account_001"]')
    expect(failed.exists()).toBe(true)
    // 原因照展; title 不得出现哨兵
    expect(failed.text()).toContain('柜台未返回错误信息')
    expect(failed.attributes('title')).toBeUndefined()
    expect(wrapper.text()).not.toContain('-1')
  })

  it('无 last_error 时不展示「上次失败」行', async () => {
    const store = await prepare({ accounts: ['account_001'] })
    store.applyTdStatus('account_001', {
      account_id: 'account_001',
      state: 'Ready',
      date: '20260808',
      login_time: '2026-08-08 08:45:32',
      progress_desc: '就绪',
      progress_min: 0,
      progress_max: 10,
      progress_current: 10,
      settlement_unconfirmed: false,
      last_error: null,
      ext: {},
    })
    const { wrapper } = mountCard(store)

    expect(wrapper.find('[data-test="td-last-error-account_001"]').exists()).toBe(false)
  })

  // ===== #790：本会话「结算单未确认」降级标记（契约 td-status §2.1/§2.4）=====
  // 两次结算确认尝试均无响应后继续登录链：会话能运行、下单可能被柜台拒绝。它既不是
  // 失败态（无失败徽章），也不复用「上次失败」行（那是历史原因，两者可同时存在）。

  it('settlement_unconfirmed=true 时卡片显示「结算单未确认」并给出风险说明', async () => {
    const store = await prepare({ accounts: ['account_001'] })
    store.applyTdStatus('account_001', {
      account_id: 'account_001',
      state: 'Ready',
      date: '20260808',
      login_time: '2026-08-08 08:45:32',
      progress_desc: '就绪',
      progress_min: 0,
      progress_max: 10,
      progress_current: 10,
      settlement_unconfirmed: true,
      last_error: null,
      ext: {},
    })
    useProgressStore().applyProgress('account_001', { min: 0, max: 10, current: 10, desc: '就绪' })
    const { wrapper } = mountCard(store)

    const row = wrapper.find('[data-test="td-account-row-account_001"]')
    const marker = row.find('[data-test="td-settlement-unconfirmed-account_001"]')
    expect(marker.exists()).toBe(true)
    expect(marker.text()).toBe('结算单未确认')
    expect(marker.attributes('title')).toContain('下单可能被拒')
    // 它是会话降级标记，不是失败态：徽章仍是「已登录」，失败徽章不出现
    expect(row.find('[data-test="td-account-state"]').classes()).toContain('ds-status--done')
    expect(row.find('[data-test="td-account-state"]').classes()).not.toContain('ds-status--failed')
    expect(row.find('[data-test="td-last-error-account_001"]').exists()).toBe(false)
  })

  it('settlement_unconfirmed=false 时不显示「结算单未确认」', async () => {
    const store = await prepare({ accounts: ['account_001'] })
    store.applyTdStatus('account_001', {
      account_id: 'account_001',
      state: 'Ready',
      date: '20260808',
      login_time: '2026-08-08 08:45:32',
      progress_desc: '就绪',
      progress_min: 0,
      progress_max: 10,
      progress_current: 10,
      settlement_unconfirmed: false,
      last_error: null,
      ext: {},
    })
    const { wrapper } = mountCard(store)

    expect(wrapper.find('[data-test="td-settlement-unconfirmed-account_001"]').exists()).toBe(false)
  })

  it('未确认标记与「上次失败」是两行独立信息（同时存在时不互相顶掉）', async () => {
    const store = await prepare({ accounts: ['account_001'] })
    store.applyTdStatus('account_001', {
      account_id: 'account_001',
      state: 'PositionQueryFailed',
      date: '20260808',
      login_time: '2026-08-08 08:45:32',
      progress_desc: '持仓查询失败',
      progress_min: 0,
      progress_max: 10,
      progress_current: 8,
      settlement_unconfirmed: true,
      last_error: {
        code: 'position_rejected', message: '', error_id: 7, timestamp: 1_700_000_000,
      },
      ext: {},
    })
    useProgressStore().applyProgress('account_001', { min: 0, max: 10, current: 8, desc: '持仓查询失败' })
    const { wrapper } = mountCard(store)

    const row = wrapper.find('[data-test="td-account-row-account_001"]')
    expect(row.find('[data-test="td-settlement-unconfirmed-account_001"]').text()).toBe('结算单未确认')
    const failed = row.find('[data-test="td-last-error-account_001"]')
    expect(failed.exists()).toBe(true)
    expect(failed.text()).toContain('上次失败：持仓查询失败')
    // 失败态徽章同时成立：三个结论各说各的，不与标记混成一行
    expect(row.find('[data-test="td-account-state"]').classes()).toContain('ds-status--failed')
  })
})

describe('TdInterfaceCard · 接口非 Running（ADR 0053 / 契约 rest §4）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    tdAccountsPending.__resetForTests()
    tdGatewayPending.__resetForTests()
    loginAsAdmin()
  })

  afterEach(() => {
    useTdAccountsStore().dispose()
  })

  it('显示进程状态与「启动进程」；账户写按钮全部禁用并给出原因', async () => {
    const store = await prepare({ running: false })
    const { wrapper } = mountCard(store)

    expect(wrapper.find('[data-test="td-interface-state"]').text()).toContain('已停止')
    expect(wrapper.find('[data-test="td-interface-start"]').exists()).toBe(true)

    for (const testId of [
      'td-card-add-account', 'td-edit-account_001', 'td-toggle-account_001', 'td-remove-account_001',
    ]) {
      const button = wrapper.find(`[data-test="${testId}"]`)
      expect(button.exists()).toBe(true)
      expect(button.attributes('disabled')).toBeDefined()
      expect(button.attributes('title')).toContain('未运行')
    }
  })

  it('点击「启动进程」调 start 恢复；pending 等进程状态回报，不得以删除重加代替', async () => {
    const store = await prepare({ running: false })
    vi.mocked(tdGatewaysApi.start).mockResolvedValue({ ok: true })
    const { wrapper } = mountCard(store)

    await wrapper.find('[data-test="td-interface-start"]').trigger('click')
    await flushPromises()

    expect(tdGatewaysApi.start).toHaveBeenCalledWith('dztd_ctp')
    // HTTP 200 只表示已写通道：按钮进入 pending（等 process_status），不是「已恢复」
    await wrapper.setProps({ tdInterface: store.interfaces[0] })
    expect(store.gatewayStartPending('dztd_ctp')).toBe(true)
    expect(wrapper.find('[data-test="td-interface-start"]').attributes('disabled')).toBeDefined()

    // WS 进程状态到 Running → pending 清除、按钮消失
    useProcessStore().applyProcessStatus({ name: 'dztd_ctp', state: 'Running', pid: 100 })
    await flushPromises()
    await wrapper.setProps({ tdInterface: store.interfaces[0] })
    expect(store.gatewayStartPending('dztd_ctp')).toBe(false)
    expect(wrapper.find('[data-test="td-interface-start"]').exists()).toBe(false)
  })

  it('Running 时不渲染「启动进程」按钮', async () => {
    const store = await prepare()
    const { wrapper } = mountCard(store)

    expect(wrapper.find('[data-test="td-interface-start"]').exists()).toBe(false)
  })

  it('网关非 Running：状态列显示「未启动」并说明原因，残留进度不得冒充「已登录」', async () => {
    const store = await prepare({ running: false })
    // 进程没跑就不可能有可用会话：上一次会话残留的进度镜像不能拿来渲染「已登录」
    useProgressStore().applyProgress('account_001', { min: 0, max: 10, current: 10 })
    const { wrapper } = mountCard(store)

    const statusCell = wrapper.find('[data-test="td-account-status"]')
    expect(statusCell.attributes('title')).toBe('交易接口进程未运行，无法登录')
    expect(statusCell.find('[data-test="td-account-state"]').classes()).toContain('ds-status--idle')
    expect(statusCell.find('.ds-status__text').text()).toBe('未启动')
  })

  it('网关非 Running 且上次登录失败：徽章仍是「未启动」，失败原因行保留但不挂阶段文案', async () => {
    const store = await prepare({ running: false })
    // 失败态/进度都是上一次会话的残留：进程停了，它们不构成当前会话结论
    store.applyTdStatus('account_001', {
      account_id: 'account_001',
      state: 'LoginFailed',
      date: '',
      login_time: '',
      progress_desc: '登录失败',
      progress_min: 0,
      progress_max: 10,
      progress_current: 5,
      settlement_unconfirmed: false,
      last_error: { code: 'login_rejected', message: 'CTP:用户密码错误', error_id: 3, timestamp: 1_700_000_000 },
      ext: {},
    })
    useProgressStore().applyProgress('account_001', { min: 0, max: 10, current: 5 })
    const { wrapper } = mountCard(store)

    const statusCell = wrapper.find('[data-test="td-account-status"]')
    expect(statusCell.attributes('title')).toBe('交易接口进程未运行，无法登录')
    expect(statusCell.find('[data-test="td-account-state"]').classes()).toContain('ds-status--idle')
    expect(statusCell.find('.ds-status__text').text()).toBe('未启动')
    expect(wrapper.find('[data-test="td-account-status-desc"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-last-error-account_001"]').exists()).toBe(true)
  })
})

describe('TdInterfaceCard · 删除交易接口（ADR 0053 决策 3 / 契约 rest §2.10 预检 5）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    tdAccountsPending.__resetForTests()
    tdGatewayPending.__resetForTests()
    loginAsAdmin()
  })

  afterEach(() => {
    useTdAccountsStore().dispose()
    // 跳转用例往 Element.prototype 挂了 scrollIntoView 桩，用完摘掉，避免污染后续用例
    delete (Element.prototype as { scrollIntoView?: unknown }).scrollIntoView
  })

  it('有账户时按钮仍可点：点击打开说明弹窗（名称 + ID + 解决路径），不发删除请求', async () => {
    const store = await prepare({
      accounts: ['account_001', 'account_002'],
      accountNames: { account_001: '主账户' },
    })
    const { wrapper } = mountCard(store)

    const button = wrapper.find('[data-test="td-interface-remove"]')
    // 主流设计系统立场：不因「已知前置条件不满足」禁用按钮——禁用态不解释原因，
    // 且进不了 Tab 序、收不到悬停/焦点/点击事件（对一部分人完全不可访问）
    expect(button.attributes('disabled')).toBeUndefined()
    expect(button.attributes('title')).toContain('需先删除')

    await button.trigger('click')
    await flushPromises()

    const blocked = wrapper.find('[data-test="td-interface-remove-blocked"]')
    expect(blocked.exists()).toBe(true)
    // 账户名称（空名回落 ID，ADR 0056 决策 3）+ 账户 ID 都要列出，并给出解决路径
    expect(blocked.text()).toContain('主账户')
    expect(blocked.text()).toContain('account_001')
    expect(blocked.text()).toContain('account_002')
    expect(blocked.text()).toContain('先删除')
    // 说明弹窗不是确认框：不出现「确认删除」，底部只有关闭
    expect(wrapper.find('[data-test="td-interface-remove-confirm"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-interface-remove-blocked-close"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="td-interface-remove-confirm-text"]').exists()).toBe(false)
    expect(tdGatewaysApi.remove).not.toHaveBeenCalled()
    // 手机端以底部面板呈现（scoped 媒体查询挂在这个专属 class 上）
    expect(wrapper.find('.modal-stub').classes()).toContain('td-card__blocked-modal')
  })

  it('说明弹窗用真实 Modal（Teleport 到 body）：class 经 $attrs 透传到遮罩并挂在 body 下（#1119）', async () => {
    const store = await prepare({ accounts: ['account_001'] })
    const wrapper = mount(TdInterfaceCard, {
      props: { tdInterface: store.interfaces[0] },
      // 只 stub 与本用例无关的子组件；Modal 用真实实现（Teleport + 焦点陷阱 + 滚动锁）
      global: { stubs: { Icon: stubs.Icon, Dropdown: stubs.Dropdown } },
      attachTo: document.body,
    })
    try {
      await wrapper.find('[data-test="td-interface-remove"]').trigger('click')
      await flushPromises()

      const overlay = document.body.querySelector<HTMLElement>('.modal-overlay')
      expect(overlay, '真实 Modal 未渲染到 document.body').not.toBeNull()
      // Teleport 根不会自动继承 attrs：Modal 必须经 $attrs 把 class 绑回遮罩，
      // 否则手机底部面板规则（.td-card__blocked-modal）静默失效
      expect(overlay!.classList.contains('td-card__blocked-modal'), 'class 未落到遮罩上').toBe(true)
      expect(overlay!.parentElement).toBe(document.body)
      expect(overlay!.querySelector('[data-test="td-interface-remove-blocked"]')).not.toBeNull()
      expect(overlay!.querySelector('[data-test="td-interface-remove-confirm"]')).toBeNull()
    } finally {
      wrapper.unmount()
      document.body.querySelectorAll('.modal-overlay').forEach(el => el.remove())
    }
  })

  it('手机底部面板规则用 :global(.td-card__blocked-modal ...)：Teleport 后父 scoped id 命中不到遮罩', () => {
    const source = readFileSync(
      join(dirname(fileURLToPath(import.meta.url)), '..', 'TdInterfaceCard.vue'),
      'utf8',
    )
    for (const selector of [
      ':global(.td-card__blocked-modal)',
      ':global(.td-card__blocked-modal .ds-dialog)',
      ':global(.td-card__blocked-modal .ds-dialog__foot)',
    ]) {
      expect(source, `缺少 ${selector}`).toContain(selector)
    }
    // 不能回到依赖父组件 scoped id 的 :deep(.ds-dialog) 写法（teleported 节点拿不到 data-v-*）
    expect(source, '不得回到依赖父 scoped id 的 :deep(.ds-dialog) 规则')
      .not.toMatch(/\.td-card__blocked-modal\s+:deep\(/)
  })

  it('说明弹窗内每条账户可跳转到卡片内对应账户行（滚动到视野 + 短暂高亮）', async () => {
    const store = await prepare({
      accounts: ['account_001', 'account_002'],
      accountNames: { account_002: '二号账户' },
    })
    const { wrapper } = mountCard(store)
    // jsdom 没有 scrollIntoView 实现（直接调用会抛 TypeError）：用可断言桩顶替
    const scrollIntoView = vi.fn()
    Object.defineProperty(Element.prototype, 'scrollIntoView', {
      value: scrollIntoView,
      configurable: true,
      writable: true,
    })

    await wrapper.find('[data-test="td-interface-remove"]').trigger('click')
    await flushPromises()
    await wrapper.find('[data-test="td-remove-blocked-goto-account_002"]').trigger('click')
    await flushPromises()

    // 账户就在同页卡片里：关掉弹窗、滚到目标行并高亮，不跳到别的页面丢上下文
    expect(wrapper.find('[data-test="td-interface-remove-blocked"]').exists()).toBe(false)
    expect(scrollIntoView).toHaveBeenCalledTimes(1)
    expect(wrapper.find('[data-test="td-account-row-account_002"]').classes())
      .toContain('td-card__row--flash')
    expect(wrapper.find('[data-test="td-account-row-account_001"]').classes())
      .not.toContain('td-card__row--flash')
    // 高亮由组件内 1.6s 定时器清除：卸载会走 onBeforeUnmount 清掉它。
    // 不卸载时，定时器会在**后续用例**里触发这次挂载的重渲染，使同文件后段的
    // 「会话控制双按钮」变成偶发红（`npx vitest run src/components/trading` 13 文件并行可复现）。
    wrapper.unmount()
  })

  it('跳转高亮在 1.6s 后自动清除（视觉提示不长期滞留）', async () => {
    const store = await prepare({ accounts: ['account_001'] })
    // 只在这一段接管定时器：跳转高亮用的就是 setTimeout，推进即可断言清除时机
    vi.useFakeTimers()
    try {
      const { wrapper } = mountCard(store)
      Object.defineProperty(Element.prototype, 'scrollIntoView', {
        value: vi.fn(), configurable: true, writable: true,
      })

      await wrapper.find('[data-test="td-interface-remove"]').trigger('click')
      await wrapper.find('[data-test="td-remove-blocked-goto-account_001"]').trigger('click')
      // 定时器起在 jumpToAccount 的 nextTick 回调里，再等一拍让它落定
      await wrapper.vm.$nextTick()
      const row = () => wrapper.find('[data-test="td-account-row-account_001"]')
      expect(row().classes()).toContain('td-card__row--flash')

      vi.advanceTimersByTime(1600)
      await wrapper.vm.$nextTick()
      expect(row().classes()).not.toContain('td-card__row--flash')
      wrapper.unmount()
    } finally {
      vi.useRealTimers()
    }
  })

  it('零账户：二次确认写明停止进程 + 从启动配置移除 + 不可撤销；取消不删', async () => {
    const store = await prepare({ accounts: [] })
    vi.mocked(tdGatewaysApi.remove).mockResolvedValue({ ok: true })
    const { wrapper } = mountCard(store)

    await wrapper.find('[data-test="td-interface-remove"]').trigger('click')
    await flushPromises()

    const confirmText = wrapper.find('[data-test="td-interface-remove-confirm-text"]')
    expect(confirmText.exists()).toBe(true)
    expect(confirmText.text()).toContain('CTP 交易接口')
    const dialogText = wrapper.find('.modal-stub').text()
    expect(dialogText).toContain('停止')
    expect(dialogText).toContain('启动配置中移除')
    expect(dialogText).toContain('不可撤销')

    // 取消：不发请求
    await wrapper.find('.modal-footer-stub .ds-btn--secondary').trigger('click')
    await flushPromises()
    expect(tdGatewaysApi.remove).not.toHaveBeenCalled()

    // 重新打开并确认 → 发 DELETE；成功不弹本地 toast（ADR 0080 决策 4：操作受理回执不进 toast 面）
    await wrapper.find('[data-test="td-interface-remove"]').trigger('click')
    await wrapper.find('[data-test="td-interface-remove-confirm"]').trigger('click')
    await flushPromises()

    expect(tdGatewaysApi.remove).toHaveBeenCalledWith('dztd_ctp')
    expect(wrapper.find('[data-test="td-interface-remove-confirm-text"]').exists()).toBe(false)
  })

  it('服务端 409 gateway_has_accounts（前端镜像过期）→ 关闭确认框，复用同一个说明弹窗', async () => {
    const store = await prepare({ accounts: [] })
    vi.mocked(tdGatewaysApi.remove).mockRejectedValue(Object.assign(
      new Error('gateway has accounts'),
      { status: 409, body: { error: 'gateway has accounts', code: 'gateway_has_accounts' } },
    ))
    const { wrapper } = mountCard(store)

    // 镜像里没有账户 → 正常进入二次确认
    await wrapper.find('[data-test="td-interface-remove"]').trigger('click')
    await flushPromises()
    expect(wrapper.find('[data-test="td-interface-remove-confirm-text"]').exists()).toBe(true)

    await wrapper.find('[data-test="td-interface-remove-confirm"]').trigger('click')
    await flushPromises()

    // 权威判定以后端为准：确认框关闭，改由同一套说明弹窗呈现（不降级为确认框内的行内错误）
    expect(wrapper.find('[data-test="td-interface-remove-confirm-text"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-interface-remove-error"]').exists()).toBe(false)
    const blocked = wrapper.find('[data-test="td-interface-remove-blocked"]')
    expect(blocked.exists()).toBe(true)
    expect(blocked.text()).toContain('仍有账户')
    expect(blocked.text()).not.toContain('gateway')
    // 失败已清 pending（usePending 失败路径），用户可修正后重试
    expect(store.gatewayRemovePending('dztd_ctp')).toBe(false)
  })

  it('其它失败仍留在确认框内用行内文案（不误开说明弹窗）', async () => {
    const store = await prepare({ accounts: [] })
    vi.mocked(tdGatewaysApi.remove).mockRejectedValue(Object.assign(
      new Error('gateway not found'),
      { status: 404, body: { error: 'gateway not found', code: 'gateway_not_found' } },
    ))
    const { wrapper } = mountCard(store)

    await wrapper.find('[data-test="td-interface-remove"]').trigger('click')
    await flushPromises()
    await wrapper.find('[data-test="td-interface-remove-confirm"]').trigger('click')
    await flushPromises()

    expect(wrapper.find('[data-test="td-interface-remove-blocked"]').exists()).toBe(false)
    const error = wrapper.find('[data-test="td-interface-remove-error"]')
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('交易接口不存在')
    expect(error.text()).not.toContain('gateway_not_found')
  })

  it('移除请求在途：启动/添加/编辑/启停/删除账户全部禁用并提示原因（堵同页竞态）', async () => {
    const store = await prepare({ running: false, accounts: [] })
    vi.mocked(tdGatewaysApi.remove).mockResolvedValue({ ok: true })
    await store.removeGateway('dztd_ctp')
    expect(store.gatewayRemovePending('dztd_ctp')).toBe(true)

    const { wrapper } = mountCard(store)

    // 启动进程：remove 在途时禁用并提示原因，点击不下发
    const start = wrapper.find('[data-test="td-interface-start"]')
    expect(start.attributes('disabled')).toBeDefined()
    expect(start.attributes('title')).toContain('移除请求已下发')
    await start.trigger('click')
    await flushPromises()
    expect(tdGatewaysApi.start).not.toHaveBeenCalled()

    // 添加账户：禁用并提示原因，点击不打开表单
    const addAccount = wrapper.find('[data-test="td-card-add-account"]')
    expect(addAccount.attributes('disabled')).toBeDefined()
    expect(addAccount.attributes('title')).toContain('移除请求已下发')
    await addAccount.trigger('click')
    await flushPromises()
    expect(wrapper.find('[data-test="td-form-gateway"]').exists()).toBe(false)

    // 删除接口按钮本身也处于 pending 禁用态
    expect(wrapper.find('[data-test="td-interface-remove"]').attributes('disabled')).toBeDefined()
  })
})

describe('TdInterfaceCard · 账户操作（契约 rest §2.9.7/§2.9.10、ADR 0051）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    tdAccountsPending.__resetForTests()
    tdGatewayPending.__resetForTests()
    loginAsAdmin()
  })

  afterEach(() => {
    useTdAccountsStore().dispose()
  })

  it('卡片内添加账户：表单无网关下拉，提交带卡片 gateway', async () => {
    const store = await prepare({ accounts: [] })
    vi.mocked(tdApi.addAccount).mockResolvedValue({ ok: true })
    const { wrapper } = mountCard(store)

    await wrapper.find('[data-test="td-card-add-account"]').trigger('click')
    await flushPromises()

    // gateway 由卡片固定传入并只读展示，不再有下拉选择（ADR 0053）
    expect(wrapper.find('[data-test="td-form-gateway"]').text()).toBe('dztd_ctp')
    expect(wrapper.find('.dropdown-stub').exists()).toBe(false)
    expect(wrapper.find('.ds-dropdown').exists()).toBe(false)
    expect(wrapper.find('select').exists()).toBe(false)

    await wrapper.find('[data-test="td-form-account-id"]').setValue('account_new')
    await wrapper.find('[data-test="td-form-account-name"]').setValue('主账户')
    await wrapper.find('input[placeholder="broker_id"]').setValue('9999')
    await wrapper.find('input[placeholder="登录密码"]').setValue('secret')
    await flushPromises()

    await wrapper.find('[data-test="td-form-submit"]').trigger('click')
    await flushPromises()

    expect(tdApi.addAccount).toHaveBeenCalledWith(expect.objectContaining({
      gateway: 'dztd_ctp',
      account: expect.objectContaining({
        account_id: 'account_new',
        account_name: '主账户',
        enabled: true,
      }),
    }))
  })

  it('合约字典持久化开关：勾选后随 add 与 update 提交（#624 / ADR 0071 决策 5）', async () => {
    // 默认关（多账户共享同一个 PersistWriter，全开会让同一合约被写 N 遍、updated_at 反复刷）；
    // 勾选后必须真的下发，否则「配了不生效」——与该字段的整条存在理由相反。
    const store = await prepare({ accounts: [] })
    vi.mocked(tdApi.addAccount).mockResolvedValue({ ok: true })
    const { wrapper } = mountCard(store)

    await wrapper.find('[data-test="td-card-add-account"]').trigger('click')
    await flushPromises()
    await wrapper.find('[data-test="td-form-account-id"]').setValue('account_sync')
    await wrapper.find('input[placeholder="broker_id"]').setValue('9999')
    await wrapper.find('input[placeholder="登录密码"]').setValue('secret')
    // 默认未勾选
    const toggle = wrapper.find('[data-test="td-form-sync-instruments"]')
    expect((toggle.element as HTMLInputElement).checked).toBe(false)
    await toggle.setValue(true)
    await flushPromises()

    await wrapper.find('[data-test="td-form-submit"]').trigger('click')
    await flushPromises()

    expect(tdApi.addAccount).toHaveBeenCalledWith(expect.objectContaining({
      account: expect.objectContaining({ account_id: 'account_sync', sync_instruments: true }),
    }))
  })

  it('合约字典持久化开关：编辑时回填镜像值并随 patch 提交，且不触发 ext（不要求 Idle）', async () => {
    const store = await prepare()
    store.applyTdConfig('dztd_ctp', {
      qry_min_interval_ms: 1100,
      accounts: [{
        account_id: 'account_001',
        account_name: '主账户',
        enabled: true,
        sync_instruments: true,
        ext: { broker_id: '9999', password: '****' },
      }],
      ext: {},
    })
    vi.mocked(tdApi.updateAccount).mockResolvedValue({ ok: true })
    const { wrapper } = mountCard(store)

    await wrapper.find('[data-test="td-edit-account_001"]').trigger('click')
    await flushPromises()
    const toggle = wrapper.find('[data-test="td-form-sync-instruments"]')
    // 回填自配置镜像（契约 td-config §2.2），不是恒 false
    expect((toggle.element as HTMLInputElement).checked).toBe(true)
    await toggle.setValue(false)
    await flushPromises()
    await wrapper.find('[data-test="td-form-submit"]').trigger('click')
    await flushPromises()

    const [accountId, patch] = vi.mocked(tdApi.updateAccount).mock.calls[0]
    expect(accountId).toBe('account_001')
    expect(patch.sync_instruments).toBe(false)
    // 它不是连接参数：不带 ext 才能在会话在线时被接受（契约 §2.1 状态保护）
    expect(patch).not.toHaveProperty('ext')
  })

  it('删除账户必须先二次确认：未确认不发 DELETE，确认后才发', async () => {
    const store = await prepare()
    vi.mocked(tdApi.removeAccount).mockResolvedValue({ ok: true })
    const { wrapper } = mountCard(store)

    await wrapper.find('[data-test="td-remove-account_001"]').trigger('click')
    await flushPromises()

    expect(wrapper.find('[data-test="td-remove-confirm-text"]').exists()).toBe(true)
    expect(wrapper.find('.modal-stub').text()).toContain('已存在的交易数据不会被删除')
    expect(tdApi.removeAccount).not.toHaveBeenCalled()

    await wrapper.find('[data-test="td-remove-confirm"]').trigger('click')
    await flushPromises()

    expect(tdApi.removeAccount).toHaveBeenCalledWith('account_001')
  })

  it('已登录（Ready）账户删除同样必须先确认：确认框与登录状态无关，确认后才发 DELETE', async () => {
    // 契约 rest §4：无论账户是否登录，删除都必须先弹一次确认（防误删）；网关侧
    // RemoveAccount 不受状态保护（契约 td-config §2.1），不做「先登出才能删」的前置。
    const store = await prepare()
    store.applyTdStatus('account_001', {
      account_id: 'account_001',
      state: 'Ready',
      date: '20260808',
      login_time: '2026-08-08 08:45:32',
      progress_desc: 'ready',
      progress_min: 0,
      progress_max: 10,
      progress_current: 10,
      settlement_unconfirmed: false,
      last_error: null,
      ext: {},
    })
    // 状态列的进度/就绪态以契约 progress 镜像为唯一入口（td_rtn_status 的 progress_* 是历史兼容）
    useProgressStore().applyProgress('account_001', { min: 0, max: 10, current: 10 })
    vi.mocked(tdApi.removeAccount).mockResolvedValue({ ok: true })
    const { wrapper } = mountCard(store)

    expect(wrapper.find('[data-test="td-account-state"] .ds-status__text').text()).toBe('已登录')
    expect(wrapper.find('.modal-stub').exists()).toBe(false)

    await wrapper.find('[data-test="td-remove-account_001"]').trigger('click')
    await flushPromises()

    const modal = wrapper.find('.modal-stub')
    expect(modal.exists()).toBe(true)
    // 契约 rest §4：确认框写清三段影响范围（配置移除 / 会话销毁并推 Offline / 交易数据不删）
    expect(modal.text()).toContain('配置将从该交易接口的配置文件中移除')
    expect(modal.text()).toContain('若该账户当前有活跃会话，会话会被销毁并推送离线状态')
    expect(modal.text()).toContain('已存在的交易数据不会被删除')
    expect(tdApi.removeAccount).not.toHaveBeenCalled()

    await wrapper.find('[data-test="td-remove-confirm"]').trigger('click')
    await flushPromises()

    expect(tdApi.removeAccount).toHaveBeenCalledWith('account_001')
  })

  it('会话控制双按钮（ADR 0051）：未登录仅登录可点，就绪仅登出可点；点击下发对应 REST', async () => {
    const store = await prepare()
    useProgressStore().applyProgress('account_001', { min: 0, max: 10, current: 0 })
    vi.mocked(tdApi.loginAccount).mockResolvedValue({ ok: true })
    vi.mocked(tdApi.logoutAccount).mockResolvedValue({ ok: true })
    const { wrapper } = mountCard(store)

    const login = wrapper.find('[data-test="td-login-account_001"]')
    const logout = wrapper.find('[data-test="td-logout-account_001"]')
    expect(login.attributes('disabled')).toBeUndefined()
    expect(logout.attributes('disabled')).toBeDefined()

    await login.trigger('click')
    await flushPromises()
    expect(tdApi.loginAccount).toHaveBeenCalledWith('account_001')

    useProgressStore().applyProgress('account_001', { min: 0, max: 10, current: 10 })
    await flushPromises()
    await wrapper.setProps({ tdInterface: store.interfaces[0] })
    expect(wrapper.find('[data-test="td-login-account_001"]').attributes('disabled')).toBeDefined()
    const readyLogout = wrapper.find('[data-test="td-logout-account_001"]')
    expect(readyLogout.attributes('disabled')).toBeUndefined()

    await readyLogout.trigger('click')
    await flushPromises()
    expect(tdApi.logoutAccount).toHaveBeenCalledWith('account_001')
  })

  it('会话与配置动作同处「操作」列：登录 → 登出 │ 编辑 → 启停 → 暂停交易 → 删除 → 更多（#509/#586/#931）', async () => {
    const store = await prepare()
    const { wrapper } = mountCard(store)

    const cells = wrapper.find('[data-test="td-account-row-account_001"]').findAll('td')
    // 列序：账户名称 | 启用 | 状态 | 交易日 | 登录时间 | 操作
    expect(cells[5].classes()).toContain('td-card__col-actions')
    const buttons = cells[5].findAll('button')
    expect(buttons.map(button => button.attributes('data-test'))).toEqual([
      'td-login-account_001',
      'td-logout-account_001',
      'td-edit-account_001',
      'td-toggle-account_001',
      // 暂停交易（合规 5.5.1 / #586）：**紧挨启停**——两者是最容易被混为一谈的一对，
      // 放在一起才能让用户/验收方看出它们是两个不同的开关（启停拦连接、暂停拦报单）。
      'td-toggle-paused-account_001',
      'td-remove-account_001',
      // 共享「更多」菜单触发器（#931）：既有 6 个操作入口保留，追加在行尾
      'td-more-account_001',
    ])
    // 会话两键 = 文字按钮（与 md LoginPanel 同变体）；配置图标键（编辑/启停/删除）+ 更多触发器
    expect(buttons[0].classes()).toEqual(expect.arrayContaining(['ds-btn--sm', 'ds-btn--primary']))
    expect(buttons[1].classes()).toEqual(expect.arrayContaining(['ds-btn--sm', 'ds-btn--danger-subtle']))
    for (const index of [2, 3, 5, 6]) expect(buttons[index].classes()).toContain('ds-btn--icon')
    // 暂停交易是**文字**按钮：应急处置入口，验收方要一眼认出并截图（ADR 0070 决策 1）
    expect(buttons[4].classes()).not.toContain('ds-btn--icon')
    expect(buttons[4].text()).toBe('暂停交易')
    // 「更多」触发器声明菜单语义
    expect(buttons[6].attributes('aria-haspopup')).toBe('menu')
    expect(buttons[6].attributes('aria-expanded')).toBe('false')
    // 两组之间的 1px 分隔存在；状态列只剩 StatusIndicator（不再放会话按钮，避免该列撑成多行）
    expect(cells[5].find('.td-card__actions-divider').exists()).toBe(true)
    expect(cells[2].findAll('button')).toHaveLength(0)
  })

  it('启停走 UpdateAccount 的 {enabled}（契约 rest §2.9.7 唯一写端点），成功不弹本地 toast', async () => {
    const store = await prepare()
    vi.mocked(tdApi.updateAccount).mockResolvedValue({ ok: true })
    const successSpy = vi.spyOn(useToastStore(), 'success')
    const { wrapper } = mountCard(store)

    await wrapper.find('[data-test="td-toggle-account_001"]').trigger('click')
    await flushPromises()

    expect(tdApi.updateAccount).toHaveBeenCalledWith('account_001', { enabled: false })
    // ADR 0080 决策 4：操作受理回执不属 UI 通知面，成功不再弹 toast
    expect(successSpy).not.toHaveBeenCalled()
  })

  // 失败出口收敛：账户写失败由 store.error → 页面统一 error toast 承载，
  // 组件不再自己弹一条（否则同一条失败在交易账户页弹两遍）。
  it('账户写失败不弹本地 toast：失败文案走 store.error（页面统一出口）', async () => {
    const store = await prepare()
    vi.mocked(tdApi.updateAccount).mockRejectedValue(new Error('boom'))
    const errorSpy = vi.spyOn(useToastStore(), 'error')
    const { wrapper } = mountCard(store)

    await wrapper.find('[data-test="td-toggle-account_001"]').trigger('click')
    await flushPromises()

    expect(store.error).toBeTruthy()
    expect(errorSpy).not.toHaveBeenCalled()
  })

  // ===== 暂停交易（合规 5.5.1 / #586 / 契约 td-config §2.2）=====

  it('暂停交易走 UpdateAccount 的 {trading_paused}，不碰 enabled', async () => {
    const store = await prepare()
    vi.mocked(tdApi.updateAccount).mockResolvedValue({ ok: true })
    const { wrapper } = mountCard(store)

    await wrapper.find('[data-test="td-toggle-paused-account_001"]').trigger('click')
    await flushPromises()

    // **两个开关是不同字段**（ADR 0070 决策 7）：暂停只改 trading_paused。
    // 若误发 enabled，用户看到的是「账户被禁用」，会话会被拒——与暂停的语义完全相反。
    expect(tdApi.updateAccount).toHaveBeenCalledWith('account_001', { trading_paused: true })
    const body = vi.mocked(tdApi.updateAccount).mock.calls[0][1]
    expect(body).not.toHaveProperty('enabled')
  })

  it('暂停中的账户：行上显示「暂停交易」徽章，按钮改为「恢复交易」', async () => {
    // 徽章是「这个账户为什么下不进单」的唯一答案（不在行上就无法自查）。
    // 文案用「暂停交易」而不是「已停用」：会话仍在线、撤单仍可用。
    const store = await prepare()
    store.applyTdConfig('dztd_ctp', {
      qry_min_interval_ms: 1100,
      accounts: [{
        account_id: 'account_001', enabled: true, trading_paused: true,
        risk_control_enabled: false, ext: { broker_id: '9999', password: '****' },
      }],
      ext: {},
    })
    const { wrapper } = mountCard(store)
    await flushPromises()

    const badge = wrapper.find('[data-test="td-account-paused"]')
    expect(badge.exists()).toBe(true)
    expect(badge.text()).toBe('暂停交易')
    const button = wrapper.find('[data-test="td-toggle-paused-account_001"]')
    expect(button.text()).toBe('恢复交易')
  })

  it('暂停差异「撤单不受影响」由按钮 title 承载（成功 toast 已删，文案不得丢）', async () => {
    // 票面原话：暂停只拦报单、不拦撤单，这个行为差异要在 UI 文案里讲清楚，
    // 否则验收方可能以为「暂停了还能撤单」是缺陷。ADR 0080 决策 4 删除成功 toast 后，
    // 该差异改由暂停按钮的 title 承载（#586）。
    const store = await prepare()
    vi.mocked(tdApi.updateAccount).mockResolvedValue({ ok: true })
    const { wrapper } = mountCard(store)

    const button = wrapper.find('[data-test="td-toggle-paused-account_001"]')
    expect(button.attributes('title')).toContain('撤单不受影响')

    await button.trigger('click')
    await flushPromises()

    expect(tdApi.updateAccount).toHaveBeenCalledWith('account_001', { trading_paused: true })
    // 成功不再弹本地 toast（含暂停/恢复的「已提交」文案）
    expect(useToastStore().items).toHaveLength(0)
  })

  it('progress 中间态（current < max）登出可点 = 强制中断，登录禁用（ADR 0051）', async () => {
    const store = await prepare()
    useProgressStore().applyProgress('account_001', { min: 0, max: 10, current: 2 })
    const { wrapper } = mountCard(store)

    expect(wrapper.find('[data-test="td-login-account_001"]').attributes('disabled')).toBeDefined()
    expect(wrapper.find('[data-test="td-logout-account_001"]').attributes('disabled')).toBeUndefined()
  })

  it('网关未运行：登录/登出双按钮禁用并提示先启动接口进程', async () => {
    const store = await prepare({ running: false })
    const { wrapper } = mountCard(store)

    const login = wrapper.find('[data-test="td-login-account_001"]')
    const logout = wrapper.find('[data-test="td-logout-account_001"]')
    expect(login.attributes('disabled')).toBeDefined()
    expect(logout.attributes('disabled')).toBeDefined()
    expect(login.attributes('title')).toContain('交易接口未运行，请先点击「启动进程」')
    expect(logout.attributes('title')).toContain('交易接口未运行，请先点击「启动进程」')
  })

  it('本卡添加在途时添加按钮禁用（spinner），不影响其他卡片入口（addPendingFor 按网关）', async () => {
    const store = await prepare({ accounts: [] })
    vi.mocked(tdApi.addAccount).mockResolvedValue({ ok: true })
    const { wrapper } = mountCard(store)

    await wrapper.find('[data-test="td-card-add-account"]').trigger('click')
    await flushPromises()
    await wrapper.find('[data-test="td-form-account-id"]').setValue('account_new')
    await wrapper.find('input[placeholder="broker_id"]').setValue('9999')
    await wrapper.find('input[placeholder="登录密码"]').setValue('secret')
    await flushPromises()
    await wrapper.find('[data-test="td-form-submit"]').trigger('click')
    await flushPromises()

    expect(store.addPendingFor('dztd_ctp')).toBe(true)
    expect(wrapper.find('[data-test="td-card-add-account"]').attributes('disabled')).toBeDefined()
  })

  it('表单校验拦住缺失必填项：不填 broker_id 时提交按钮禁用（本地预检）', async () => {
    const store = await prepare({ accounts: [] })
    const { wrapper } = mountCard(store)

    await wrapper.find('[data-test="td-card-add-account"]').trigger('click')
    await flushPromises()
    await wrapper.find('[data-test="td-form-account-id"]').setValue('account_new')
    await flushPromises()

    expect(wrapper.find('[data-test="td-form-submit"]').attributes('disabled')).toBeDefined()
    expect(wrapper.find('[data-test="td-form-validation"]').text()).toContain('经纪公司代码')
  })

  it('唯一性冲突 → 表单内提示归属网关且不发请求（契约 rest §2.9.7 预检 4）', async () => {
    const store = await prepare({
      accounts: [],
      registryAccounts: [{ account_id: 'taken', gateway: 'dztd_xtp' }],
    })
    vi.mocked(tdApi.addAccount).mockResolvedValue({ ok: true })
    const { wrapper } = mountCard(store)

    await wrapper.find('[data-test="td-card-add-account"]').trigger('click')
    await flushPromises()
    await wrapper.find('[data-test="td-form-account-id"]').setValue('taken')
    await wrapper.find('input[placeholder="broker_id"]').setValue('9999')
    await wrapper.find('input[placeholder="登录密码"]').setValue('secret')
    await flushPromises()
    await wrapper.find('[data-test="td-form-submit"]').trigger('click')
    await flushPromises()

    const error = wrapper.find('[data-test="td-form-error"]')
    expect(error.exists()).toBe(true)
    expect(error.text()).toContain('占用')
    expect(error.text()).toContain('dztd_xtp')
    expect(tdApi.addAccount).not.toHaveBeenCalled()
  })

  it('编辑账户：UpdateAccount patch 不含 account_id，密码留空不提交（契约 td-config §2.1/§2.3）', async () => {
    const store = await prepare()
    // 配置镜像提供 ext（密码恒脱敏）与展示名，编辑表单据此回填
    store.applyTdConfig('dztd_ctp', {
      qry_min_interval_ms: 1100,
      accounts: [{
        account_id: 'account_001',
        account_name: '主账户',
        enabled: true,
        ext: { broker_id: '9999', password: '****' },
      }],
      ext: {},
    })
    vi.mocked(tdApi.updateAccount).mockResolvedValue({ ok: true })
    const { wrapper } = mountCard(store)

    await wrapper.find('[data-test="td-edit-account_001"]').trigger('click')
    await flushPromises()
    // 编辑态密码留空 = 不修改（占位说明），不把 **** 当密码回填
    expect(wrapper.find('input[placeholder="留空 = 不修改密码"]').exists()).toBe(true)
    expect((wrapper.find('input[placeholder="留空 = 不修改密码"]').element as HTMLInputElement).value).toBe('')
    // 账户名称回填**原值**（不是回落 id）；账户 ID 只读且不可改
    const nameInput = wrapper.find('[data-test="td-form-account-name"]')
      .element as HTMLInputElement
    expect(nameInput.value).toBe('主账户')
    expect((wrapper.find('[data-test="td-form-account-id"]').element as HTMLInputElement).readOnly).toBe(true)

    // 弹窗标题用展示名（用户可见文案不用裸 id）
    expect(wrapper.find('.modal-stub').attributes('data-title')).toBe('编辑交易账户：主账户')

    await wrapper.find('[data-test="td-form-submit"]').trigger('click')
    await flushPromises()

    expect(tdApi.updateAccount).toHaveBeenCalledTimes(1)
    const [accountId, patch] = vi.mocked(tdApi.updateAccount).mock.calls[0]
    expect(accountId).toBe('account_001')
    expect(patch).not.toHaveProperty('account_id')
    // 改名走同一端点（ADR 0056 决策 3）；未改名时提交原值同样合法
    expect(patch.account_name).toBe('主账户')
    // 连接参数没变化 → patch 不带 ext：网关因此不会触发 Idle 状态保护
    expect(patch).not.toHaveProperty('ext')
  })

  it('在线改名：patch 只带通用层字段、不带 ext（网关 requires_idle 只看 ext，ADR 0056 决策 3 / #470 AC4）', async () => {
    const store = await prepare()
    store.applyTdConfig('dztd_ctp', {
      qry_min_interval_ms: 1100,
      accounts: [{
        account_id: 'account_001',
        account_name: '旧名字',
        enabled: true,
        ext: { broker_id: '9999', password: '****' },
      }],
      ext: {},
    })
    // 会话就绪态是常态（改名不要求账户 Idle）：progress 到 max = 已登录
    useProgressStore().applyProgress('account_001', { min: 0, max: 10, current: 10 })
    vi.mocked(tdApi.updateAccount).mockResolvedValue({ ok: true })
    const { wrapper } = mountCard(store)

    await wrapper.find('[data-test="td-edit-account_001"]').trigger('click')
    await flushPromises()
    await wrapper.find('[data-test="td-form-account-name"]').setValue('新的账户名')
    await flushPromises()
    await wrapper.find('[data-test="td-form-submit"]').trigger('click')
    await flushPromises()

    const [accountId, patch] = vi.mocked(tdApi.updateAccount).mock.calls[0]
    expect(accountId).toBe('account_001')
    expect(patch.account_name).toBe('新的账户名')
    expect(patch).not.toHaveProperty('account_id')
    // 关键：网关 requires_idle(UpdateAccount) 对「params 含非空 ext」才要求 Idle
    //（apps/ctp/td/td_config.h）；纯改名 patch 不带 ext 才能在会话在线时被接受
    expect(patch).not.toHaveProperty('ext')
  })

  it('连接参数变化才带 ext，且只带变化字段（未变化字段由网关字段级 merge 保留旧值）', async () => {
    const store = await prepare()
    store.applyTdConfig('dztd_ctp', {
      qry_min_interval_ms: 1100,
      accounts: [{
        account_id: 'account_001',
        account_name: '主账户',
        enabled: true,
        ext: { broker_id: '9999', product_info: 'prod', password: '****' },
      }],
      ext: {},
    })
    vi.mocked(tdApi.updateAccount).mockResolvedValue({ ok: true })
    const { wrapper } = mountCard(store)

    await wrapper.find('[data-test="td-edit-account_001"]').trigger('click')
    await flushPromises()
    await wrapper.find('input[placeholder="broker_id"]').setValue('8888')
    await wrapper.find('input[placeholder="留空 = 不修改密码"]').setValue('newpass')
    await flushPromises()
    await wrapper.find('[data-test="td-form-submit"]').trigger('click')
    await flushPromises()

    const [, patch] = vi.mocked(tdApi.updateAccount).mock.calls[0]
    // 只下发真正变化的连接参数（broker_id 改了、密码填了）；product_info 未变不出现
    expect(patch.ext).toEqual({ broker_id: '8888', password: 'newpass' })
  })

  it('账户名称留空提交 = 清空名字并回落 id（契约 td-config §2.1/§2.2）', async () => {
    const store = await prepare()
    store.applyTdConfig('dztd_ctp', {
      qry_min_interval_ms: 1100,
      accounts: [{
        account_id: 'account_001',
        account_name: '主账户',
        enabled: true,
        ext: { broker_id: '9999', password: '****' },
      }],
      ext: {},
    })
    vi.mocked(tdApi.updateAccount).mockResolvedValue({ ok: true })
    const { wrapper } = mountCard(store)

    await wrapper.find('[data-test="td-edit-account_001"]').trigger('click')
    await flushPromises()
    await wrapper.find('[data-test="td-form-account-name"]').setValue('')
    await flushPromises()
    await wrapper.find('[data-test="td-form-submit"]').trigger('click')
    await flushPromises()

    const [, patch] = vi.mocked(tdApi.updateAccount).mock.calls[0]
    expect(patch.account_name).toBe('')
  })

  it('表单本地校验：account_id 字符集（空白 / 冒号 / 点号 / 路径分隔符）与长度、account_name 长度（契约 rest §2.9.7 预检 4）', async () => {
    const store = await prepare({ accounts: [] })
    const { wrapper } = mountCard(store)
    await wrapper.find('[data-test="td-card-add-account"]').trigger('click')
    await flushPromises()

    const idInput = wrapper.find('[data-test="td-form-account-id"]')
    const nameInput = wrapper.find('[data-test="td-form-account-name"]')
    const validation = () => wrapper.find('[data-test="td-form-validation"]')
    const disabled = () => wrapper.find('[data-test="td-form-submit"]').attributes('disabled')

    // 合法 ASCII 账户 ID + 中文名 → 仍因缺 broker_id 被拦（说明前两条没误报）
    await idInput.setValue('00001')
    await wrapper.find('input[placeholder="broker_id"]').setValue('9999')
    await wrapper.find('input[placeholder="登录密码"]').setValue('secret')
    await flushPromises()
    expect(disabled()).toBeUndefined()

    // 字符集只禁 `:`、`/`、`\`、`.`——紧邻字节（`;`、`[`、`]`）必须仍放行，防正则区间误禁
    await idInput.setValue('a-b_c;[1]')
    await flushPromises()
    expect(wrapper.find('[data-test="td-form-validation"]').exists()).toBe(false)
    expect(disabled()).toBeUndefined()
    await idInput.setValue('00001')
    await flushPromises()

    // 冒号是历史复合键分隔符，契约 §2.2 明确禁用
    await idInput.setValue('000:01')
    await flushPromises()
    expect(validation().text()).toContain('账户 ID 只能使用可见 ASCII 字符')
    expect(disabled()).toBeDefined()

    // 空格同样非法
    await idInput.setValue('000 01')
    await flushPromises()
    expect(validation().text()).toContain('账户 ID 只能使用可见 ASCII 字符')

    // 点号与路径分隔符会破坏网关按 account_id 构造的 CTP 流目录（契约 td-config §2.2 /
    // §7、ADR 0057：`/`、`\` 可穿越目录，`.`/`..`/Windows 尾点归一造成目录碰撞）
    for (const id of ['000.01', '000/01', '000\\01', '..']) {
      await idInput.setValue(id)
      await flushPromises()
      expect(validation().text()).toContain('账户 ID 只能使用可见 ASCII 字符')
      expect(disabled()).toBeDefined()
    }

    // 超过 31 字节（32 个字符）
    await idInput.setValue('a'.repeat(32))
    await flushPromises()
    expect(validation().text()).toContain('账户 ID 不能超过 31 字节')
    expect(disabled()).toBeDefined()

    // 中文账户名称按 UTF-8 字节计：64 字节 = 21 个汉字 + 1 个 ASCII 字节
    await idInput.setValue('00001')
    await nameInput.setValue('账'.repeat(22))
    await flushPromises()
    expect(validation().text()).toContain('账户名称不能超过 64 字节')
    expect(disabled()).toBeDefined()

    // 控制字符非法（契约 td-config §2.2）
    await nameInput.setValue('主\t账户')
    await flushPromises()
    expect(validation().text()).toContain('账户名称不能包含控制字符')
  })

  it('非 admin：接口级按钮不渲染，账户写按钮禁用并给出原因', async () => {
    loginAsUser()
    const store = await prepare({ running: false })
    const { wrapper } = mountCard(store)

    // 契约 AC5：非 admin 无添加/删除/启停接口按钮（不是禁用）
    expect(wrapper.find('[data-test="td-interface-start"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-interface-remove"]').exists()).toBe(false)
    // 账户写按钮保留在页面上但禁用（现有权限行为保持）
    const addAccount = wrapper.find('[data-test="td-card-add-account"]')
    expect(addAccount.exists()).toBe(true)
    expect(addAccount.attributes('disabled')).toBeDefined()
    expect(addAccount.attributes('title')).toContain('仅管理员')
    expect(wrapper.find('[data-test="td-edit-account_001"]').attributes('disabled')).toBeDefined()
    expect(wrapper.find('[data-test="td-login-account_001"]').attributes('disabled')).toBeDefined()
  })
})

describe('TdInterfaceCard · 行操作「更多」菜单与改密入口（#931）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    tdAccountsPending.__resetForTests()
    tdGatewayPending.__resetForTests()
    loginAsAdmin()
  })

  afterEach(() => {
    useTdAccountsStore().dispose()
  })

  function readyStatus(overrides: Partial<TdStatusPayload> = {}): TdStatusPayload {
    return {
      account_id: 'account_001',
      state: 'Ready',
      date: '20260808',
      login_time: '2026-08-08 08:45:32',
      progress_desc: 'ready',
      progress_min: 0,
      progress_max: 10,
      progress_current: 10,
      settlement_unconfirmed: false,
      last_error: null,
      ext: {},
      ...overrides,
    }
  }

  async function setStatusReady(
    store: TdAccountsStoreView,
    wrapper: ReturnType<typeof mountCard>['wrapper'],
    overrides: Partial<TdStatusPayload> = {},
  ): Promise<void> {
    store.applyTdStatus('account_001', readyStatus(overrides))
    await flushPromises()
    await wrapper.setProps({ tdInterface: store.interfaces[0] })
  }

  it('admin + 网关 Running + 账户 Ready：「更多」→「修改密码」可用并打开改密弹窗', async () => {
    const store = await prepare({ accountNames: { account_001: '主账户' } })
    const { wrapper } = mountCard(store)
    await setStatusReady(store, wrapper)

    const trigger = wrapper.find('[data-test="td-more-account_001"]')
    expect(trigger.exists()).toBe(true)
    expect(trigger.attributes('aria-haspopup')).toBe('menu')
    expect(trigger.attributes('aria-expanded')).toBe('false')
    expect(trigger.attributes('aria-label')).toContain('更多操作')
    await trigger.trigger('click')
    expect(wrapper.find('[data-test="td-more-account_001"]').attributes('aria-expanded')).toBe('true')
    const menu = wrapper.find('[role="menu"]')
    expect(menu.exists()).toBe(true)

    const item = wrapper.find('[data-test="more-menu-item-change_password"]')
    expect(item.exists()).toBe(true)
    expect(item.attributes('role')).toBe('menuitem')
    expect(item.text()).toBe('修改密码')
    expect(item.attributes('disabled')).toBeUndefined()
    expect(item.attributes('title')).toContain('交易登录密码或资金密码')
    expect(wrapper.find('[data-test="td-password-dialog"]').exists()).toBe(false)

    await item.trigger('click')
    // 选择后菜单关闭；改密弹窗打开（TdInterfaceCard.spec 用 Modal stub 渲染 slot）
    expect(wrapper.find('[role="menu"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-password-dialog"]').exists()).toBe(true)
    expect(wrapper.find('.modal-stub').attributes('data-title')).toBe('修改交易账户密码')
    expect(wrapper.find('[data-test="td-password-old"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="td-password-new"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="td-password-confirm"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="td-password-account"]').text()).toContain('主账户')
    wrapper.unmount()
  })

  it('暂停交易不阻止改密：trading_paused=true 但账户 Ready 时菜单项仍可用', async () => {
    const store = await prepare()
    store.applyTdConfig('dztd_ctp', {
      qry_min_interval_ms: 1100,
      accounts: [{
        account_id: 'account_001',
        enabled: true,
        trading_paused: true,
        risk_control_enabled: false,
        ext: { broker_id: '9999', password: '****' },
      }],
      ext: {},
    })
    const { wrapper } = mountCard(store)
    await setStatusReady(store, wrapper)
    expect(wrapper.find('[data-test="td-account-paused"]').exists()).toBe(true)

    await wrapper.find('[data-test="td-more-account_001"]').trigger('click')
    const item = wrapper.find('[data-test="more-menu-item-change_password"]')
    expect(item.attributes('disabled')).toBeUndefined()
    await item.trigger('click')
    expect(wrapper.find('[data-test="td-password-dialog"]').exists()).toBe(true)
    wrapper.unmount()
  })

  it('账户未 Ready：菜单项禁用并给出可读原因（title），点击不打开弹窗', async () => {
    const store = await prepare()
    const { wrapper } = mountCard(store)
    await wrapper.find('[data-test="td-more-account_001"]').trigger('click')
    const item = wrapper.find('[data-test="more-menu-item-change_password"]')
    expect(item.attributes('disabled')).toBeDefined()
    expect(item.attributes('aria-disabled')).toBe('true')
    expect(item.attributes('title')).toContain('未就绪')
    await item.trigger('click')
    expect(wrapper.find('[data-test="td-password-dialog"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('账户 Ready 判据（isTdAccountReady）：状态镜像优先——非 Ready 时禁用，即使进度已到端点', async () => {
    const store = await prepare()
    const { wrapper } = mountCard(store)
    useProgressStore().applyProgress('account_001', { min: 0, max: 10, current: 10 })
    await flushPromises()
    await wrapper.setProps({ tdInterface: store.interfaces[0] })
    // 状态镜像存在且非 Ready（LoggedIn）时以状态镜像为准，即使进度已到端点也不能改密
    await setStatusReady(store, wrapper, {
      state: 'LoggedIn',
      progress_current: 10,
    })
    await wrapper.find('[data-test="td-more-account_001"]').trigger('click')
    const item = wrapper.find('[data-test="more-menu-item-change_password"]')
    expect(item.attributes('disabled')).toBeDefined()
    expect(item.attributes('title')).toContain('未就绪')
    wrapper.unmount()
  })

  it('账户 Ready 判据（isTdAccountReady）：状态镜像未到达不回落进度端点；无 REST 信封可回落时保守禁用', async () => {
    const store = await prepare()
    const { wrapper } = mountCard(store)
    useProgressStore().applyProgress('account_001', { min: 0, max: 10, current: 10 })
    await flushPromises()
    await wrapper.setProps({ tdInterface: store.interfaces[0] })
    await wrapper.find('[data-test="td-more-account_001"]').trigger('click')
    const item = wrapper.find('[data-test="more-menu-item-change_password"]')
    // 进度到 max 不再是就绪判据（共享判据 isTdAccountReady 只回落 REST 信封 online_accounts；
    // 交易账户页不加载委托/资金 REST 信封，状态帧未到达时保守禁用，等 td_rtn_status 到达）
    expect(item.attributes('disabled')).toBeDefined()
    expect(item.attributes('title')).toContain('未就绪')
    // 状态帧到达 Ready 后立刻可用（状态镜像为唯一致用依据）
    await setStatusReady(store, wrapper)
    expect(wrapper.find('[data-test="more-menu-item-change_password"]').attributes('disabled')).toBeUndefined()
    wrapper.unmount()
  })

  it('目标网关未运行：菜单项禁用并提示先启动接口进程', async () => {
    const store = await prepare({ running: false })
    const { wrapper } = mountCard(store)
    // 即使残留状态 Ready，网关非 Running 也不可用（进程没跑没有可用会话）
    await setStatusReady(store, wrapper)
    await wrapper.find('[data-test="td-more-account_001"]').trigger('click')
    const item = wrapper.find('[data-test="more-menu-item-change_password"]')
    expect(item.attributes('disabled')).toBeDefined()
    expect(item.attributes('title')).toContain('交易接口未运行')
    await item.trigger('click')
    expect(wrapper.find('[data-test="td-password-dialog"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('非 admin：菜单项禁用并说明仅管理员可修改；既有只读口径保持', async () => {
    loginAsUser()
    const store = await prepare()
    const { wrapper } = mountCard(store)
    await setStatusReady(store, wrapper)
    await wrapper.find('[data-test="td-more-account_001"]').trigger('click')
    const item = wrapper.find('[data-test="more-menu-item-change_password"]')
    expect(item.attributes('disabled')).toBeDefined()
    expect(item.attributes('title')).toContain('仅管理员')
    await item.trigger('click')
    expect(wrapper.find('[data-test="td-password-dialog"]').exists()).toBe(false)
    wrapper.unmount()
  })
})

describe('TdInterfaceCard · 行操作「更多」菜单出入金入口（#932）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    tdAccountsPending.__resetForTests()
    tdGatewayPending.__resetForTests()
    localStorage.clear()
    loginAsAdmin()
  })

  afterEach(() => {
    useTdAccountsStore().dispose()
  })

  function readyStatus(overrides: Partial<TdStatusPayload> = {}): TdStatusPayload {
    return {
      account_id: 'account_001',
      state: 'Ready',
      date: '20260808',
      login_time: '2026-08-08 08:45:32',
      progress_desc: 'ready',
      progress_min: 0,
      progress_max: 10,
      progress_current: 10,
      settlement_unconfirmed: false,
      last_error: null,
      ext: {},
      ...overrides,
    }
  }

  async function setStatusReady(
    store: TdAccountsStoreView,
    wrapper: ReturnType<typeof mountCard>['wrapper'],
    overrides: Partial<TdStatusPayload> = {},
  ): Promise<void> {
    store.applyTdStatus('account_001', readyStatus(overrides))
    await flushPromises()
    await wrapper.setProps({ tdInterface: store.interfaces[0] })
  }

  it('菜单项顺序为「出入金」「修改密码」；admin + 网关 Running + 账户 Ready 时「出入金」可用并打开出入金弹窗', async () => {
    const store = await prepare({ accountNames: { account_001: '主账户' } })
    const { wrapper } = mountCard(store)
    await setStatusReady(store, wrapper)

    await wrapper.find('[data-test="td-more-account_001"]').trigger('click')
    const items = wrapper.findAll('[role="menuitem"]')
    expect(items).toHaveLength(2)
    expect(items.map(item => item.text())).toEqual(['出入金', '修改密码'])
    for (const item of items) expect(item.attributes('role')).toBe('menuitem')

    const transfer = wrapper.find('[data-test="more-menu-item-transfer"]')
    expect(transfer.exists()).toBe(true)
    expect(transfer.attributes('disabled')).toBeUndefined()
    expect(transfer.attributes('title')).toContain('入金')
    expect(transfer.attributes('title')).toContain('出金')
    expect(wrapper.find('[data-test="td-transfer-dialog"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-password-dialog"]').exists()).toBe(false)

    await transfer.trigger('click')
    // 选择后菜单关闭；出入金弹窗打开，不误开改密弹窗
    expect(wrapper.find('[role="menu"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-transfer-dialog"]').exists()).toBe(true)
    expect(wrapper.find('.modal-stub').attributes('data-title')).toBe('交易账户出入金')
    expect(wrapper.find('[data-test="td-transfer-amount"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="td-transfer-account"]').text()).toContain('主账户')
    expect(wrapper.find('[data-test="td-password-dialog"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('修改密码入口仍只打开改密弹窗（既有行为不回归）', async () => {
    const store = await prepare()
    const { wrapper } = mountCard(store)
    await setStatusReady(store, wrapper)
    await wrapper.find('[data-test="td-more-account_001"]').trigger('click')
    await wrapper.find('[data-test="more-menu-item-change_password"]').trigger('click')
    expect(wrapper.find('[data-test="td-password-dialog"]').exists()).toBe(true)
    expect(wrapper.find('[data-test="td-transfer-dialog"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('暂停交易不阻止出入金：trading_paused=true 但账户 Ready 时菜单项仍可用', async () => {
    const store = await prepare()
    store.applyTdConfig('dztd_ctp', {
      qry_min_interval_ms: 1100,
      accounts: [{
        account_id: 'account_001',
        enabled: true,
        trading_paused: true,
        risk_control_enabled: false,
        ext: { broker_id: '9999', password: '****' },
      }],
      ext: {},
    })
    const { wrapper } = mountCard(store)
    await setStatusReady(store, wrapper)

    await wrapper.find('[data-test="td-more-account_001"]').trigger('click')
    const transfer = wrapper.find('[data-test="more-menu-item-transfer"]')
    expect(transfer.attributes('disabled')).toBeUndefined()
    await transfer.trigger('click')
    expect(wrapper.find('[data-test="td-transfer-dialog"]').exists()).toBe(true)
    wrapper.unmount()
  })

  it('账户未 Ready：出入金菜单项禁用并给出可读原因，点击不打开弹窗', async () => {
    const store = await prepare()
    const { wrapper } = mountCard(store)
    await wrapper.find('[data-test="td-more-account_001"]').trigger('click')
    const transfer = wrapper.find('[data-test="more-menu-item-transfer"]')
    expect(transfer.attributes('disabled')).toBeDefined()
    expect(transfer.attributes('aria-disabled')).toBe('true')
    expect(transfer.attributes('title')).toContain('未就绪')
    await transfer.trigger('click')
    expect(wrapper.find('[data-test="td-transfer-dialog"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('目标网关未运行：出入金菜单项禁用并提示先启动接口进程', async () => {
    const store = await prepare({ running: false })
    const { wrapper } = mountCard(store)
    await setStatusReady(store, wrapper)
    await wrapper.find('[data-test="td-more-account_001"]').trigger('click')
    const transfer = wrapper.find('[data-test="more-menu-item-transfer"]')
    expect(transfer.attributes('disabled')).toBeDefined()
    expect(transfer.attributes('title')).toContain('交易接口未运行')
    await transfer.trigger('click')
    expect(wrapper.find('[data-test="td-transfer-dialog"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('非 admin：出入金菜单项禁用并说明仅管理员可用；点击不打开弹窗', async () => {
    loginAsUser()
    const store = await prepare()
    const { wrapper } = mountCard(store)
    await setStatusReady(store, wrapper)
    await wrapper.find('[data-test="td-more-account_001"]').trigger('click')
    const transfer = wrapper.find('[data-test="more-menu-item-transfer"]')
    expect(transfer.attributes('disabled')).toBeDefined()
    expect(transfer.attributes('title')).toContain('仅管理员')
    await transfer.trigger('click')
    expect(wrapper.find('[data-test="td-transfer-dialog"]').exists()).toBe(false)
    wrapper.unmount()
  })
})

describe('TdInterfaceCard · 账户表原生列宽（#1179，共享列宽引擎）', () => {
  const STORAGE_KEY = 'dztrader:table-column-state:v1:1'
  const PAGE_ID = 'trading-accounts:interface-accounts'
  const COLUMNS: Array<[string, string, number]> = [
    ['account', '账户名称', 220],
    ['enabled', '启用', 170],
    ['status', '状态', 180],
    ['day', '交易日', 124],
    ['time', '登录时间', 108],
    ['actions', '操作', 360],
  ]

  beforeEach(() => {
    setActivePinia(createPinia())
    vi.resetAllMocks()
    tdAccountsPending.__resetForTests()
    tdGatewayPending.__resetForTests()
    loginAsAdmin()
    localStorage.clear()
  })

  afterEach(() => {
    useTdAccountsStore().dispose()
    localStorage.clear()
  })

  function pageWidths(): Record<string, number> {
    const raw = localStorage.getItem(STORAGE_KEY)
    if (raw === null) return {}
    const parsed = JSON.parse(raw) as Record<string, { widths?: Record<string, number> }>
    return parsed[PAGE_ID]?.widths ?? {}
  }

  function headerWidths(wrapper: VueWrapper): string[] {
    return wrapper.findAll('.td-card__table thead th')
      .map(th => (th.element as HTMLElement).style.width)
  }

  function cellWidths(wrapper: VueWrapper, accountId = 'account_001'): string[] {
    return wrapper.find(`[data-test="td-account-row-${accountId}"]`).findAll('td')
      .map(td => (td.element as HTMLElement).style.width)
  }

  it('默认自适应宽度 + 手柄语义与同源宽度（8px/13px 估算公式手算字面量）', async () => {
    const store = await prepare({ accounts: ['account_001'] })
    const { wrapper } = mountCard(store)

    // account(text, minWidth 200)：表头「账户名称」=52 / 值 account_001=11×8=88 → 200+20=220
    // enabled(text 150)：表头 26 / 值「已启用」=39 → 150+20=170
    // status(text, minWidth 160)：值「—」=13 → 160+20=180
    // day(date 104, minWidth 88)：表头 39 / 值 13 → 104+20=124
    // time(time 88, minWidth 72)：表头「登录时间」=52 / 值 13 → 88+20=108；actions 固定 360
    const expected = COLUMNS.map(([, , width]) => `${width}px`)
    expect(headerWidths(wrapper)).toEqual(expected)
    expect(cellWidths(wrapper)).toEqual(expected)

    for (const [key, label, width] of COLUMNS.slice(0, 5)) {
      const handle = wrapper.find(`[data-test="td-account-resize-${key}"]`)
      expect(handle.exists(), `缺少手柄 ${key}`).toBe(true)
      expect(handle.attributes('role')).toBe('separator')
      expect(handle.attributes('aria-label')).toBe(`调整 ${label} 列宽`)
      expect(handle.attributes('aria-valuenow')).toBe(String(width))
    }
    // 固定宽操作列无手柄
    expect(wrapper.findAll('.td-card__table thead th')[5]!.find('[role="separator"]').exists()).toBe(false)
    expect(wrapper.find('[data-test="td-account-resize-actions"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('超 640 封顶 + title 全文；未截断格无 title；TableTextCell 内层 max-width = 列宽 - 20', async () => {
    const store = await prepare({ accounts: ['account_001'] })
    const longMessage = 'x'.repeat(90)
    store.applyTdStatus('account_001', {
      account_id: 'account_001',
      state: 'Idle',
      date: '',
      login_time: '',
      progress_desc: '',
      progress_min: 0,
      progress_max: 1,
      progress_current: 0,
      settlement_unconfirmed: false,
      last_error: { code: 'auth_timeout', message: longMessage, error_id: 0, timestamp: 0 },
      ext: {},
    })
    const { wrapper } = mountCard(store)

    // status 列：'上次失败：'（5 非 ASCII = 65）+ 90×8 = 785 > 616 → 640；title = 各行以空格连接
    expect(headerWidths(wrapper)[2]).toBe('640px')
    const row = wrapper.find('[data-test="td-account-row-account_001"]')
    const statusTd = row.findAll('td')[2]!
    expect((statusTd.element as HTMLElement).style.width).toBe('640px')
    expect(statusTd.attributes('title')).toBe(`未启动 上次失败：${longMessage}`)
    expect((statusTd.find('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe('620px')
    // enabled 短文本不截断 → td 不挂 title
    expect(row.findAll('td')[1]!.attributes('title')).toBeUndefined()
    wrapper.unmount()
  })

  it('键盘 ArrowRight / ArrowLeft 覆盖 ±16px、夹 64–1200 并落盘到 interface-accounts 页条；重挂载仍生效', async () => {
    const store = await prepare({ accounts: ['account_001'] })
    const { wrapper } = mountCard(store)
    const handle = () => wrapper.find('[data-test="td-account-resize-day"]')
    expect(pageWidths()).toEqual({})

    await handle().trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(wrapper)[3]).toBe('140px')
    expect(cellWidths(wrapper)[3]).toBe('140px')
    expect(handle().attributes('aria-valuenow')).toBe('140')
    expect(pageWidths()).toEqual({ day: 140 })
    const stored = JSON.parse(localStorage.getItem(STORAGE_KEY) ?? '{}') as Record<string, unknown>
    expect(stored[PAGE_ID]).toMatchObject({
      version: 1,
      order: COLUMNS.map(([key]) => key),
    })

    await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(headerWidths(wrapper)[3]).toBe('124px')
    for (let i = 0; i < 10; i += 1) await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(headerWidths(wrapper)[3]).toBe('64px')
    for (let i = 0; i < 80; i += 1) await handle().trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(wrapper)[3]).toBe('1200px')

    await handle().trigger('keydown', { key: 'ArrowLeft' })
    expect(pageWidths()).toEqual({ day: 1184 })
    wrapper.unmount()
    const { wrapper: remounted } = mountCard(store)
    expect(headerWidths(remounted)[3]).toBe('1184px')
    expect(remounted.find('[data-test="td-account-resize-day"]').attributes('aria-valuenow'))
      .toBe('1184')
    remounted.unmount()
  })

  it('双击手柄清除该列覆盖：回到自适应、页条 widths 清空该 key', async () => {
    const store = await prepare({ accounts: ['account_001'] })
    const { wrapper } = mountCard(store)
    await wrapper.find('[data-test="td-account-resize-account"]').trigger('keydown', { key: 'ArrowRight' })
    expect(headerWidths(wrapper)[0]).toBe('236px')
    expect(pageWidths()).toEqual({ account: 236 })

    await wrapper.find('[data-test="td-account-resize-account"]').trigger('dblclick')
    expect(headerWidths(wrapper)[0]).toBe('220px')
    expect(pageWidths()).toEqual({})
    expect(wrapper.find('[data-test="td-account-resize-account"]').attributes('aria-valuenow'))
      .toBe('220')
    wrapper.unmount()
  })

  it('固定宽操作列 360（无手柄）+ 控件列最小宽不被压扁（状态 180、账户 220）', async () => {
    const store = await prepare({ accounts: ['account_001'] })
    const { wrapper } = mountCard(store)
    const ths = wrapper.findAll('.td-card__table thead th')
    const tds = wrapper.find('[data-test="td-account-row-account_001"]').findAll('td')
    expect((ths[5]!.element as HTMLElement).style.width).toBe('360px')
    expect((tds[5]!.element as HTMLElement).style.width).toBe('360px')
    expect(ths[5]!.find('[role="separator"]').exists()).toBe(false)
    expect((ths[2]!.element as HTMLElement).style.width).toBe('180px')
    expect(Number.parseFloat((tds[2]!.element as HTMLElement).style.width)).toBeGreaterThanOrEqual(180)
    expect(Number.parseFloat((tds[0]!.element as HTMLElement).style.width)).toBeGreaterThanOrEqual(220)
    wrapper.unmount()
  })
})
