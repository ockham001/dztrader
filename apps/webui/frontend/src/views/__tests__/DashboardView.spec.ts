import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { nextTick } from 'vue'
import { DOMWrapper, mount, flushPromises } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import { useMarketSourcesStore } from '@/stores/marketSources'
import { useProgressStore } from '@/stores/progress'
import { useTdPositionsStore } from '@/stores/tdPositions'
import { useTdTradingAccountsStore } from '@/stores/tdTradingAccounts'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { useNotifyStore } from '@/stores/notify'
import {
  __resetTdBatchSchedulerForTests,
  __setTdBatchSchedulerForTests,
  useTdOrdersStore,
} from '@/stores/tdOrders'
import { useProcessStore } from '@/stores/process'
import { useStrategiesStore } from '@/stores/strategies'
import { useAuthStore } from '@/stores/auth'
import { useToastStore } from '@/stores/toast'
import { useSystemAlertsStore } from '@/stores/systemAlerts'
import { marketSourcesApi } from '@/api/marketSources'
import { tdApi } from '@/api/td'
import { strategiesApi } from '@/api/strategies'
import { userPreferencesApi } from '@/api/preferences'
import { tdOrderStatusText } from '@/composables/tdOrderView'
import { strategyStateDisplay } from '@/composables/strategyState'
import { useOrderTicket, resetOrderTicketForTest } from '@/composables/useOrderTicket'
import { resetStrategyConsoleForTest, useStrategyConsole } from '@/composables/useStrategyConsole'
import { resetFloatingWindowForTest } from '@/composables/useFloatingWindow'
import { TABLE_COLUMN_STATE_STORAGE_KEY, TABLE_COLUMN_STATE_VERSION } from '@/composables/useTableColumnState'
import {
  COLUMN_WIDTH_OVERRIDE_MAX,
  COLUMN_WIDTH_OVERRIDE_MIN,
  COLUMN_WIDTH_STEP,
} from '@/composables/columnWidthEngine'
import { installViewport } from '@/test-utils/viewportStub'
import { strategyConfig } from '@/test-utils/processConfig'
import DashboardView from '../DashboardView.vue'
import type {
  StrategyItem, TdPositionRow, TdState, TdTradingAccountRow, TdTradingAccountsResponse,
} from '@/types/api'
import type { SystemAlertsPayload, SystemAlertsPosition, TdOrderRow } from '@/types/generated'

// Dashboard 引用真实 StatusIndicator 与真实持仓/资金 store；断言页面展示的内容，
// 而不是测试自己刚写进 store 的值。
//
// #249：持仓面板已接**真实数据**（REST 基线 + WS 绝对态增量）；
// #250：账户演示面板改为「资金」面板并接真实数据（REST 基线 + WS 绝对态增量）；
// #523：委托面板接真实委托；#1007：策略面板接真实策略数据（演示数据 / 横幅 / 标签已移除）。
// 消息面板已随 ADR 0060 接入真实通知链路（REST 历史基线 + WS notify_ui 增量）。
vi.mock('@/api/marketSources', () => ({
  marketSourcesApi: { list: vi.fn() },
}))

vi.mock('@/api/strategies', () => ({
  strategiesApi: {
    list: vi.fn(),
    create: vi.fn(),
    patch: vi.fn(),
    start: vi.fn(),
    stop: vi.fn(),
    remove: vi.fn(),
  },
}))

// #1122：仪表盘委托 / 资金表接入 #859 跨设备同步适配器（顺序 / 显隐上行，列宽仅本地）。
// 默认无登录用户（beforeEach 的 user_info 不含 id）→ 适配器不发请求；同步用例显式登录并预置远端投影。
vi.mock('@/api/preferences', () => ({
  userPreferencesApi: { get: vi.fn(), put: vi.fn() },
}))

vi.mock('@/api/td', () => ({
  tdApi: {
    getPositions: vi.fn(),
    getTradingAccounts: vi.fn(),
    refreshTradingAccount: vi.fn(),
    // 契约 rest §2.9.11：批量端点只属交易数据页；仪表盘标题行批量刷新只调单账户端点
    refreshAllTradingAccounts: vi.fn(),
    // #523：仪表盘委托面板接真实委托（与「交易数据」页同一个 store）
    getOrders: vi.fn(),
    // 仪表盘挂载时重拉账户注册表（展示名来源之一，ADR 0056 决策 9）
    listAccounts: vi.fn(),
  },
}))

const ctpSource = {
  id: 1,
  source_type: 'CTP',
  source_name: 'dzmd_ctp',
  display_name: 'CTP主行情',
  ui_card: 'ctp',
  is_added: true,
  auto_login: false,
  created_at: '2026-08-01T00:00:00Z',
  updated_at: '2026-08-01T00:00:00Z',
}

function position(overrides: Partial<TdPositionRow> = {}): TdPositionRow {
  return {
    account_id: 'acc_a',
    date: '20260808',
    instrument_id: 'rb2601',
    exchange_id: 'SHFE',
    direction: 'Long',
    volume: 2,
    frozen_volume: 0,
    today_volume: 1,
    yd_volume: 1,
    price: 3512.35,
    open_price: 3510.0,
    price_decimals: 1,
    seq: 10,
    ...overrides,
  }
}

function account(overrides: Partial<TdTradingAccountRow> = {}): TdTradingAccountRow {
  return {
    account_id: 'acc_a',
    date: '20260808',
    has_data: true,
    balance: 1_234_567.89,
    available: 850_000,
    frozen: 0,
    commission: 12.5,
    margin: 150_000,
    withdraw_quota: 800_000,
    deposit: 50_000,
    withdraw: 1234.5,
    seq: 10,
    ...overrides,
  }
}

/** 无资金记录的账户行（has_data:false；date/seq/资金字段全 null，契约 rest §2.9.4） */
function emptyAccount(overrides: Partial<TdTradingAccountRow> = {}): TdTradingAccountRow {
  return account({
    date: null,
    has_data: false,
    balance: null,
    available: null,
    frozen: null,
    commission: null,
    margin: null,
    withdraw_quota: null,
    deposit: null,
    withdraw: null,
    seq: null,
    ...overrides,
  })
}

function positionListResponse(items: TdPositionRow[], overrides: Record<string, unknown> = {}) {
  return {
    available: true as const,
    trading_day: '20260808',
    online_accounts: ['acc_a'],
    items,
    next_cursor: null,
  ...overrides,
  }
}

/** 资金可用信封（契约 rest §2.9.2；资金端点不分页，next_cursor 恒 null） */
function fundListResponse(items: TdTradingAccountRow[], overrides: Record<string, unknown> = {}) {
  return {
    available: true as const,
    trading_day: '20260808',
    online_accounts: ['acc_a'],
    items,
    next_cursor: null,
    ...overrides,
  }
}

/** 委托行（契约 rest §2.9.3）；只填断言用到的字段，其余给契约默认值 */
function order(overrides: Partial<TdOrderRow> = {}): TdOrderRow {
  return {
    account_id: 'acc_a',
    date: '20260808',
    order_id: 1,
    strategy_id: '/manual',
    instrument_id: 'rb2601',
    exchange_id: 'SHFE',
    direction: 'Long',
    position_effect: 'Open',
    price_type: 'Limit',
    status: 'NotTraded',
    price: 3500,
    volume: 10,
    volume_traded: 0,
    remark: '',
    time: 36_000,
    avg_price: null,
    price_decimals: 1,
    avg_price_decimals: 1,
    seq: 1,
    sort_key: '001',
    ...overrides,
  }
}

/** 委托可用信封（契约 rest §2.9.2） */
function orderListResponse(items: TdOrderRow[], overrides: Record<string, unknown> = {}) {
  return {
    available: true as const,
    trading_day: '20260808',
    online_accounts: ['acc_a'],
    items,
    next_cursor: null,
    ...overrides,
  }
}

/** 策略列表条目（契约 rest §2.14；只填断言用到的字段，其余给默认值） */
function strategyItem(name: string, overrides: Partial<StrategyItem> = {}): StrategyItem {
  return {
    name,
    category: 'strategy',
    exe: `/data/${name}`,
    kind: 'native',
    md_source: 'dzmd_ctp',
    work_dir: '/data',
    args: [],
    env: {},
    restart: { enabled: false, max_attempts: 0, backoff_sec: 0 },
    enabled: true,
    state: 'Running',
    pid: 1234,
    restart_pending: false,
    message: '',
    ...overrides,
  }
}

/** system_alerts.positions 条目（契约 webui-ws §2.6；只填断言用到的字段，其余给默认值） */
function alertsEntry(overrides: Partial<SystemAlertsPosition> = {}): SystemAlertsPosition {
  return {
    account_id: 'acc_a',
    instrument_id: 'rb2601',
    actual_net: 0,
    strategy_net: 0,
    position_diff: 0,
    status: 'matched',
    ...overrides,
  }
}

/** system_alerts 载荷（契约 webui-ws §2.6；经 store.applyPayload 校验写入） */
function alertsPayload(overrides: Partial<SystemAlertsPayload> = {}): SystemAlertsPayload {
  return {
    evaluated_at: 1_700_000_000_000,
    positions_ready: true,
    checks: {
      md: { level: 'normal', issues: [] },
      td: { level: 'normal', issues: [] },
      stg: { level: 'normal', issues: [] },
    },
    positions: [],
    ...overrides,
  }
}

function setAlertsPayload(overrides: Partial<SystemAlertsPayload> = {}): void {
  useSystemAlertsStore().applyPayload(alertsPayload(overrides))
}

/** Modal 已 Teleport 到 body（#1119）：对话框内元素不在 wrapper 内，统一从 document.body 查 */
const bodyDom = () => new DOMWrapper(document.body)

/** 挂载仪表盘并等待持仓/资金基线到达 */
async function mountDashboard() {
  const wrapper = mount(DashboardView, { attachTo: document.body })
  await flushPromises()
  return wrapper
}

/** #1177：持仓表 13 个可调列的 key / label（字面值独立于被测实现，按拍板顺序写死） */
const POSITION_DETAIL_KEYS = [
  'longTotal', 'longToday', 'longYesterday', 'longFrozen', 'longOpenPrice', 'longPrice',
  'shortTotal', 'shortToday', 'shortYesterday', 'shortFrozen', 'shortOpenPrice', 'shortPrice',
] as const
const POSITION_DETAIL_LABELS = [
  '多总', '多今', '多昨', '多冻结', '多开仓均价', '多持仓均价',
  '空总', '空今', '空昨', '空冻结', '空开仓均价', '空持仓均价',
] as const
const POSITION_COLUMN_KEYS = ['account', ...POSITION_DETAIL_KEYS] as const
const POSITION_COLUMN_LABELS = ['账户', ...POSITION_DETAIL_LABELS] as const

/** 打开持仓表列设置对话框（#1177；与资金 / 委托「列」入口同型） */
async function openPositionSettings(
  wrapper: Awaited<ReturnType<typeof mountDashboard>>,
): Promise<void> {
  await wrapper.get('[data-test="dashboard-positions-open-column-settings"]').trigger('click')
  await nextTick()
}

/** 在已打开的持仓列设置对话框里逐个切换复选框（按传入 key 顺序） */
async function togglePositionColumnsInDialog(keys: readonly string[]): Promise<void> {
  for (const key of keys) {
    await bodyDom().get(`[data-test="td-column-visible-${key}"]`).trigger('change')
  }
  await nextTick()
}

/** 关闭列设置对话框（资金 / 委托 / 持仓共用同一个面板） */
async function closeColumnSettings(): Promise<void> {
  await bodyDom().get('[data-test="td-column-settings-close"]').trigger('click')
  await nextTick()
}

/**
 * 按账户 ID 找资金行（`data-test="fund-row"` 的 `data-account-id` 钩子）。
 *
 * `account_id` 可能被展示名替代（ADR 0056），因此不能按可见文本找；钩子保留 id 是
 * 「测试选择器稳定」的既定口径（#470）。
 */
function fundRow(wrapper: Awaited<ReturnType<typeof mountDashboard>>, accountId: string) {
  const row = wrapper.findAll('[data-test="fund-row"]')
    .find(item => item.attributes('data-account-id') === accountId)
  if (!row) throw new Error(`fund row not found: ${accountId}`)
  return row
}

/**
 * 登记一个交易账户并给进度（#509：资金面板状态列读 `tdAccounts` 行镜像，
 * 与交易账户页同一个 StatusIndicator；不再由 `online_accounts` 派生「在线/离线」）。
 *
 * 必须先于挂载调用：仪表盘挂载时 `tdAccountsStore.init()` 拉注册表，进度镜像随 Pinia
 * 单例一起生效。
 */
function seedTdAccountStatus(
  accountId: string,
  progress: { min: number; max: number; current: number; desc?: string },
  options: { settlementUnconfirmed?: boolean } = {},
): void {
  vi.mocked(tdApi.listAccounts).mockResolvedValue({
    available: true,
    accounts: [{ account_id: accountId, account_name: '', gateway: 'dztd_ctp', enabled: true }],
  })
  useProgressStore().applyProgress(accountId, progress)
  // #790：状态帧是「结算单未确认」标记的唯一来源（契约 td-status §2.1/§2.4）——先写状态镜像，
  // 行派生 settlementUnconfirmed 后资金行状态列才拿得到它。
  useTdAccountsStore().applyTdStatus(accountId, {
    account_id: accountId,
    state: 'Ready',
    date: '',
    login_time: '',
    progress_desc: '',
    progress_min: progress.min,
    progress_max: progress.max,
    progress_current: progress.current,
    settlement_unconfirmed: options.settlementUnconfirmed ?? false,
    last_error: null,
    ext: {},
  })
}

/**
 * 直接写一条状态镜像（不 mock 注册表；#792 离线行用例需要多账户各自的状态）。
 * 状态帧是「账户当前是否 Ready」的实时判据（信封只作降级回落）。
 */
function applyTdAccountState(accountId: string, state: TdState): void {
  useTdAccountsStore().applyTdStatus(accountId, {
    account_id: accountId,
    state,
    date: '',
    login_time: '',
    progress_desc: '',
    progress_min: 0,
    progress_max: 0,
    progress_current: 0,
    settlement_unconfirmed: false,
    last_error: null,
    ext: {},
  })
}

/** 切换当前登录角色（auth store 是唯一判定源，模块级共用避免多份逐字副本） */
function setRole(role: 'admin' | 'user'): void {
  useAuthStore().user = {
    id: 1,
    username: role,
    display_name: role,
    email: `${role}@x.com`,
    role,
    status: 'online',
    created_at: '2026-08-01',
  }
}

describe('DashboardView', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    localStorage.clear()
    vi.resetAllMocks()
    // #1122：列状态同步端点默认「无远端记录」（未登录用户不调用；登录用例覆盖为远端投影）
    vi.mocked(userPreferencesApi.get).mockResolvedValue({
      ok: true,
      key: 'table-column-state',
      value: null,
      version: TABLE_COLUMN_STATE_VERSION,
      updated_at: null,
    })
    vi.mocked(userPreferencesApi.put).mockResolvedValue({
      ok: true,
      key: 'table-column-state',
      value: null,
      version: TABLE_COLUMN_STATE_VERSION,
      updated_at: null,
    })
    // 列状态默认走 useBreakpoint→matchMedia：jsdom 无实现，装可编程视口桩（宽屏）
    installViewport(1024)
    vi.mocked(marketSourcesApi.list).mockResolvedValue([])
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([]))
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([]))
    vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([]))
    vi.mocked(tdApi.listAccounts).mockResolvedValue({ available: true, accounts: [] })
    vi.mocked(strategiesApi.list).mockResolvedValue([])
    // #509 资金状态列读 tdAccounts 行镜像：网关进程按 Running 造镜像，账户才有「会话」
    // （进程没跑时状态列一律「未启动」，与真实页面一致）
    useProcessStore().applyProcessStatus({ name: 'dztd_ctp', state: 'Running', pid: 1 })
    // 撤单入口仅 admin（契约 rest §2.9.13 预检 1 是权威边界，这里是界面层收敛）：
    // 默认以 admin 身份跑，撤单相关用例才有入口可断言。
    localStorage.setItem('user_info', JSON.stringify({ role: 'admin', username: 'admin' }))
    useAuthStore().restoreUser()
  })

  afterEach(() => {
    // 持仓/资金/账户注册表 store 的降级退避定时器：用例结束时统一释放
    useTdPositionsStore().dispose()
    useTdTradingAccountsStore().dispose()
    useTdOrdersStore().dispose()
    useTdAccountsStore().dispose()
    // 下单板/浮窗是模块级单例（#552/#554）：用例之间必须复位，否则「已打开的浮窗」
    // 会泄漏到下一条用例
    resetOrderTicketForTest()
    resetFloatingWindowForTest()
    resetStrategyConsoleForTest()
    vi.unstubAllGlobals()
    localStorage.clear()
    // 用例结束确认 Teleport 到 body 的弹窗无残留并兜底清理，避免跨用例 DOM 泄漏（#1119）
    const leaked = document.body.querySelector('[role="dialog"]')
    document.body.querySelectorAll('.modal-overlay').forEach((el) => el.remove())
    document.body.style.overflow = ''
    expect(leaked, '用例结束时 body 留有残留对话框').toBeNull()
  })

  // ===== #1122：仪表盘委托 / 资金表列定制（父票 #1117；契约 rest §4「列定制」）=====
  // #1177：持仓表列定制并入本 describe（复用列设置 / 同步 helper 与独立测宽 oracle）
  describe('#1122 仪表盘列定制（委托 / 资金两表；#1177 持仓表并入）', () => {
    /**
     * 声明顺序（= 默认生效顺序）；「操作」列仅 admin 时进入可用列集合、追加末位。
     * #1232：委托「合约」（`orderContract`）与资金「账户」（`fundAccount`）是固定核心首列
     * （不进对话框 / order / visible），可调列各自 8 列。
     */
    const ORDERS_KEYS = [
      'source', 'account', 'direction', 'filled', 'price', 'avgPrice', 'time', 'status',
    ]
    const ORDERS_KEYS_ADMIN = [...ORDERS_KEYS, 'action']
    const ORDERS_LABELS = ['策略ID', '账户', '买卖', '已成/总', '价格', '均价', '时间', '状态']
    const ORDERS_LABELS_ADMIN = [...ORDERS_LABELS, '操作']
    const ORDER_CORE_HEAD_KEYS = ['orderContract'] as const
    /** 含固定核心首列的完整表头 / 单元格 key 与标签（订单：合约在最前） */
    const ORDER_HEAD_KEYS = ['orderContract', ...ORDERS_KEYS]
    const ORDER_HEAD_KEYS_ADMIN = [...ORDER_HEAD_KEYS, 'action']
    const ORDER_HEAD_LABELS = ['合约', ...ORDERS_LABELS]
    const ORDER_HEAD_LABELS_ADMIN = [...ORDER_HEAD_LABELS, '操作']
    const FUNDS_KEYS = [
      'status', 'balance', 'available', 'frozen', 'margin', 'commission', 'withdraw', 'flow',
    ]
    const FUNDS_LABELS = ['状态', '权益', '可用', '冻结', '保证金', '手续费', '可取', '出入金']
    const FUND_CORE_HEAD_KEYS = ['fundAccount'] as const
    const FUND_HEAD_KEYS = ['fundAccount', ...FUNDS_KEYS]
    const FUND_HEAD_LABELS = ['账户', ...FUNDS_LABELS]
    /** 仪表盘三表（资金 / 委托 / 持仓）没有导出：传入不含「导出」承诺的引导文案（L1 约定原文） */
    const DASHBOARD_INTRO = '勾选决定显示哪些列，用上移 / 下移调整顺序；修改立即生效。'

    type Panel = 'orders' | 'funds' | 'positions'
    type DashboardWrapper = Awaited<ReturnType<typeof mountDashboard>>

    function panelClassOf(panel: Panel): string {
      return panel === 'funds' ? 'fund' : panel === 'orders' ? 'orders' : 'position'
    }

    /**
     * 三表固定核心列 key：核心列也带 `dashboard-<panel>-head-<key>` 钩子，但它们不在可调列
     * 顺序 / 列设置里，`headKeys(..., panel)` 只返回可调列生效顺序（#1231 持仓 4 列；
     * #1232 委托「合约」/ 资金「账户」各 1 列）。
     */
    const CORE_HEAD_KEYS: Record<Panel, readonly string[]> = {
      positions: ['instrument', 'diff', 'accountNet', 'strategyNet'],
      orders: ORDER_CORE_HEAD_KEYS,
      funds: FUND_CORE_HEAD_KEYS,
    }

    /** 当前生效顺序的可调表头 key（按 DOM 顺序读表头钩子；排除固定核心列） */
    function headKeys(wrapper: DashboardWrapper, panel: Panel): string[] {
      const prefix = `dashboard-${panel}-head-`
      const panelClass = panelClassOf(panel)
      return wrapper.findAll(`.dashboard-panel--${panelClass} thead th[data-test^="${prefix}"]`)
        .map(th => (th.attributes('data-test') ?? '').replace(prefix, ''))
        .filter(key => !CORE_HEAD_KEYS[panel].includes(key))
    }

    /** 含固定核心列的完整表头 key（按 DOM 顺序） */
    function allHeadKeys(wrapper: DashboardWrapper, panel: Panel): string[] {
      const prefix = `dashboard-${panel}-head-`
      const panelClass = panelClassOf(panel)
      return wrapper.findAll(`.dashboard-panel--${panelClass} thead th[data-test^="${prefix}"]`)
        .map(th => (th.attributes('data-test') ?? '').replace(prefix, ''))
    }

    /** 表头可见文本（resizer 无文本，应只有列标签本身；排除固定核心列） */
    function headLabels(wrapper: DashboardWrapper, panel: Panel): string[] {
      const panelClass = panelClassOf(panel)
      const prefix = `dashboard-${panel}-head-`
      return wrapper.findAll(`.dashboard-panel--${panelClass} thead th[data-test^="${prefix}"]`)
        .filter(th => !CORE_HEAD_KEYS[panel].includes((th.attributes('data-test') ?? '').replace(prefix, '')))
        .map(th => th.text())
    }

    /** 含固定核心列的完整表头可见文本（按 DOM 顺序） */
    function allHeadLabels(wrapper: DashboardWrapper, panel: Panel): string[] {
      const panelClass = panelClassOf(panel)
      return wrapper.findAll(`.dashboard-panel--${panelClass} thead th[data-test^="dashboard-${panel}-head-"]`)
        .map(th => th.text())
    }

    /** 数据行单元格 key（按 DOM 顺序） */
    /** VTU 的 `get()`（存在但可能缺失时）返回 Omit<DOMWrapper,'exists'>，helper 统一收这个形 */
    type RowWrapper = Omit<DOMWrapper<Element>, 'exists'>

    function rowCellKeys(row: RowWrapper, panel: Panel): string[] {
      const prefix = `dashboard-${panel}-cell-`
      return row.findAll(`td[data-test^="${prefix}"]`)
        .map(td => (td.attributes('data-test') ?? '').replace(prefix, ''))
        .filter(key => !CORE_HEAD_KEYS[panel].includes(key))
    }

    /** 含固定核心列的完整数据行单元格 key（按 DOM 顺序） */
    function allRowCellKeys(row: RowWrapper, panel: Panel): string[] {
      const prefix = `dashboard-${panel}-cell-`
      return row.findAll(`td[data-test^="${prefix}"]`)
        .map(td => (td.attributes('data-test') ?? '').replace(prefix, ''))
    }

    /** 当前对话框行 key（生效顺序，含隐藏列） */
    function dialogColumnKeys(): string[] {
      return bodyDom().findAll('[data-test^="td-column-row-"]')
        .map(row => (row.attributes('data-test') ?? '').replace('td-column-row-', ''))
    }

    /** 当前对话框行标签 */
    function dialogColumnLabels(): string[] {
      return bodyDom().findAll('[data-test^="td-column-row-"]')
        .map(row => row.get('.td-columns__label').text().replace('窄屏下不显示', '').trim())
    }

    async function openSettings(wrapper: DashboardWrapper, panel: Panel): Promise<void> {
      await wrapper.get(`[data-test="dashboard-${panel}-open-column-settings"]`).trigger('click')
      await nextTick()
    }

    async function closeSettings(): Promise<void> {
      await bodyDom().get('[data-test="td-column-settings-close"]').trigger('click')
      await nextTick()
    }

    const stateMap = (suffix = ''): Record<string, Record<string, unknown>> =>
      JSON.parse(localStorage.getItem(`${TABLE_COLUMN_STATE_STORAGE_KEY}${suffix}`) ?? '{}')

    /** 挂载带两行委托（一挂单 / 一终态）+ 两行资金的仪表盘（两表列定制断言共用） */
    async function mountWithRows(): Promise<DashboardWrapper> {
      vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
        order({ order_id: 42, instrument_id: 'rb2601', status: 'NotTraded', sort_key: '002' }),
        order({ order_id: 43, instrument_id: 'ag2602', status: 'AllTraded', volume_traded: 10, sort_key: '001' }),
      ]))
      vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
        account({ account_id: 'acc_a' }),
        account({ account_id: 'acc_b', seq: 11 }),
      ]))
      return mountDashboard()
    }

    /** 登录态（带 user.id → 列状态走按用户命名空间 + 跨设备同步；默认无 id = 纯本地） */
    function loginAs(id: number, role: 'admin' | 'user' = 'admin'): void {
      useAuthStore().user = {
        id,
        username: 'viewer',
        display_name: 'Viewer',
        email: '',
        role,
        status: 'online',
        created_at: '2026-01-01T00:00:00Z',
      }
    }

    function mockRemote(value: Record<string, unknown> | null): void {
      vi.mocked(userPreferencesApi.get).mockResolvedValue({
        ok: true,
        key: 'table-column-state',
        value,
        version: TABLE_COLUMN_STATE_VERSION,
        updated_at: value === null ? null : '2026-12-14T12:34:56Z',
      })
    }

    function cell(row: RowWrapper, panel: Panel, key: string): RowWrapper {
      return row.get(`[data-test="dashboard-${panel}-cell-${key}"]`)
    }

    function pxOf(el: RowWrapper): number {
      return Number.parseFloat((el.element as HTMLElement).style.width)
    }

    /**
     * 独立 oracle：确定性估算（ASCII 8px / 非 ASCII 13px）+ 24px 内边距，夹 64–640；
     * 内容宽 = max(表头宽 + extraHeaderWidth, 行最宽值, 显式 minWidth)，列类型不参与。
     * 不 import 引擎的测量 / clamp 函数——期望值由测试自身按契约公式独立算出。
     */
    function expectedAdaptiveWidth(
      label: string,
      values: readonly string[],
      minWidth = 0,
      extraHeaderWidth = 0,
    ): number {
      const textWidth = (text: string): number => {
        let width = 0
        for (const char of text) width += (char.codePointAt(0) ?? 0) > 0x7f ? 13 : 8
        return width
      }
      const widest = Math.max(textWidth(label) + extraHeaderWidth, ...values.map(textWidth), minWidth)
      return Math.min(640, Math.max(64, Math.ceil(widest + 24)))
    }

    /**
     * #1369 起持仓 / 资金两表可排序列带共享列头排序按钮，表头元数据 `extraHeaderWidth` 预留
     * 12px（按钮右侧指示器位）：oracle 用的字面值，独立于实现常量（不 import 被测模块）。
     */
    const SORT_HEADER_EXTRA_WIDTH = 12

    /** 表头列宽（px，来自 style.width；与 aria-valuenow / 数据单元格同源） */
    function headWidth(wrapper: DashboardWrapper, panel: Panel, key: string): number {
      return pxOf(wrapper.get(`[data-test="dashboard-${panel}-head-${key}"]`))
    }

    it('两表工具条各有同型「列」入口：打开同一列设置对话框（标题 / 自定义 intro / 默认行序）', async () => {
      const w = await mountDashboard()
      const fundsButton = w.get('.dashboard-panel--fund .dashboard-panel__tools [data-test="dashboard-funds-open-column-settings"]')
      const ordersButton = w.get('.dashboard-panel--orders .dashboard-panel__tools [data-test="dashboard-orders-open-column-settings"]')
      for (const button of [fundsButton, ordersButton]) {
        expect(button.text()).toBe('列')
        expect(button.attributes('aria-label')).toBe('列设置：显示与顺序')
      }

      await openSettings(w, 'funds')
      expect(bodyDom().get('.ds-dialog__title').text()).toBe('列设置')
      expect(bodyDom().get('.td-columns__intro').text()).toBe(DASHBOARD_INTRO)
      expect(bodyDom().get('.td-columns__intro').text()).not.toContain('导出')
      expect(dialogColumnKeys()).toEqual(FUNDS_KEYS)
      expect(dialogColumnLabels()).toEqual(FUNDS_LABELS)
      await closeSettings()

      await openSettings(w, 'orders')
      expect(bodyDom().get('.ds-dialog__title').text()).toBe('列设置')
      expect(bodyDom().get('.td-columns__intro').text()).toBe(DASHBOARD_INTRO)
      expect(dialogColumnKeys()).toEqual(ORDERS_KEYS_ADMIN)
      expect(dialogColumnLabels()).toEqual(ORDERS_LABELS_ADMIN)
      await closeSettings()
      w.unmount()
    })

    it('委托表数据驱动：表头 / 数据单元格按列定义渲染，列宽同源，列宽手柄满足无障碍语义', async () => {
      const w = await mountWithRows()
      const rows = w.findAll('[data-test="dashboard-order-row"]')
      expect(rows).toHaveLength(2)
      const row = rows[0]!

      expect(headKeys(w, 'orders')).toEqual(ORDERS_KEYS_ADMIN)
      expect(headLabels(w, 'orders')).toEqual(ORDERS_LABELS_ADMIN)
      expect(allHeadKeys(w, 'orders')).toEqual(ORDER_HEAD_KEYS_ADMIN)
      expect(allHeadLabels(w, 'orders')).toEqual(ORDER_HEAD_LABELS_ADMIN)
      for (const orderRow of rows) {
        expect(rowCellKeys(orderRow, 'orders')).toEqual(ORDERS_KEYS_ADMIN)
        expect(allRowCellKeys(orderRow, 'orders')).toEqual(ORDER_HEAD_KEYS_ADMIN)
      }
      expect(cell(row, 'orders', 'orderContract').text()).toContain('rb2601')
      expect(cell(row, 'orders', 'orderContract').find('.order-status-icon').exists()).toBe(true)

      const labels = new Map(ORDER_HEAD_KEYS_ADMIN.map((key, index) => [key, ORDER_HEAD_LABELS_ADMIN[index]!]))
      for (const key of ORDER_HEAD_KEYS_ADMIN) {
        const th = w.get(`[data-test="dashboard-orders-head-${key}"]`)
        const label = labels.get(key)!
        // th.text() 只有列标签（resizer 是空 span，不得把文本混进表头文案）
        expect(th.text()).toBe(label)
        expect(th.classes()).toContain('dashboard-panel__th')
        const resizer = th.get(`[data-test="dashboard-orders-resize-${key}"]`)
        expect(resizer.classes()).toContain('ds-col-resizer')
        expect(resizer.attributes('role')).toBe('separator')
        expect(resizer.attributes('aria-orientation')).toBe('vertical')
        expect(resizer.attributes('tabindex')).toBe('0')
        expect(resizer.attributes('aria-label')).toBe(`调整 ${label} 列宽，双击恢复自动列宽`)
        expect(resizer.attributes('title')).toBe(`调整 ${label} 列宽，双击恢复自动列宽`)
        expect(resizer.attributes('aria-valuemin')).toBe(String(COLUMN_WIDTH_OVERRIDE_MIN))
        expect(resizer.attributes('aria-valuemax')).toBe(String(COLUMN_WIDTH_OVERRIDE_MAX))
        // 表头宽度与 aria-valuenow 同源；数据行逐列同宽（DOM 顺序一致）
        const thWidth = (th.element as HTMLElement).style.width
        expect(thWidth).toMatch(/^\d+px$/)
        expect(resizer.attributes('aria-valuenow')).toBe(String(Number.parseFloat(thWidth)))
        for (const orderRow of rows) {
          expect((cell(orderRow, 'orders', key).element as HTMLElement).style.width).toBe(thWidth)
        }
      }

      // #1232：固定核心首列「合约」始终 frozen（单列冻结 → 不带 frozen-last、不绑动态偏移变量）；
      // 其余可调列（含排到首位的操作列）一律不冻结
      expect(w.get('[data-test="dashboard-orders-head-orderContract"]').classes())
        .toEqual(expect.arrayContaining(['frozen', 'dashboard-panel__th']))
      expect(w.get('[data-test="dashboard-orders-head-orderContract"]').classes()).not.toContain('frozen-last')
      expect(cell(row, 'orders', 'orderContract').classes())
        .toEqual(expect.arrayContaining(['frozen', 'cell-text', 'dashboard-panel__cell-strong']))
      expect(cell(row, 'orders', 'orderContract').classes()).not.toContain('frozen-last')
      expect((w.get('[data-test="dashboard-orders-head-orderContract"]').element as HTMLElement).style
        .getPropertyValue('--frozen-column-offset')).toBe('')
      expect((cell(row, 'orders', 'orderContract').element as HTMLElement).style
        .getPropertyValue('--frozen-column-offset')).toBe('')
      for (const key of ORDERS_KEYS_ADMIN) {
        expect(w.get(`[data-test="dashboard-orders-head-${key}"]`).classes()).not.toContain('frozen')
        expect(cell(row, 'orders', key).classes()).not.toContain('frozen')
      }
      w.unmount()
    })

    it('资金表数据驱动：表头 / 数据单元格按列定义渲染（key、标签、列宽手柄、固定首列冻结）', async () => {
      vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
        account({ account_id: 'acc_a' }),
        account({ account_id: 'acc_b', seq: 11 }),
      ]))
      const w = await mountDashboard()
      const rows = w.findAll('[data-test="fund-row"]')
      expect(rows).toHaveLength(2)
      const row = fundRow(w, 'acc_a')

      expect(headKeys(w, 'funds')).toEqual(FUNDS_KEYS)
      expect(headLabels(w, 'funds')).toEqual(FUNDS_LABELS)
      expect(allHeadKeys(w, 'funds')).toEqual(FUND_HEAD_KEYS)
      expect(allHeadLabels(w, 'funds')).toEqual(FUND_HEAD_LABELS)
      for (const fundRowEl of rows) {
        expect(rowCellKeys(fundRowEl, 'funds')).toEqual(FUNDS_KEYS)
        expect(allRowCellKeys(fundRowEl, 'funds')).toEqual(FUND_HEAD_KEYS)
      }
      expect(cell(row, 'funds', 'fundAccount').text()).toBe('acc_a')
      expect(cell(row, 'funds', 'fundAccount').attributes('title')).toBe('acc_a')
      // 状态列仍是既有 StatusIndicator（fund-status 钩子保留）
      expect(cell(row, 'funds', 'status').find('[data-test="fund-status"]').exists()).toBe(true)

      const labels = new Map(FUND_HEAD_KEYS.map((key, index) => [key, FUND_HEAD_LABELS[index]!]))
      for (const key of FUND_HEAD_KEYS) {
        const th = w.get(`[data-test="dashboard-funds-head-${key}"]`)
        const label = labels.get(key)!
        expect(th.text()).toBe(label)
        expect(th.classes()).toContain('dashboard-panel__th')
        const resizer = th.get(`[data-test="dashboard-funds-resize-${key}"]`)
        expect(resizer.attributes('role')).toBe('separator')
        expect(resizer.attributes('aria-orientation')).toBe('vertical')
        expect(resizer.attributes('tabindex')).toBe('0')
        expect(resizer.attributes('aria-label')).toBe(`调整 ${label} 列宽，双击恢复自动列宽`)
        expect(resizer.attributes('title')).toBe(`调整 ${label} 列宽，双击恢复自动列宽`)
        expect(resizer.attributes('aria-valuemin')).toBe(String(COLUMN_WIDTH_OVERRIDE_MIN))
        expect(resizer.attributes('aria-valuemax')).toBe(String(COLUMN_WIDTH_OVERRIDE_MAX))
        const thWidth = (th.element as HTMLElement).style.width
        expect(thWidth).toMatch(/^\d+px$/)
        expect(resizer.attributes('aria-valuenow')).toBe(String(Number.parseFloat(thWidth)))
        for (const fundRowEl of rows) {
          expect((cell(fundRowEl, 'funds', key).element as HTMLElement).style.width).toBe(thWidth)
        }
      }

      // #1232：固定核心首列「账户」始终 frozen（单列冻结 → 不带 frozen-last、不绑动态偏移变量）
      expect(w.get('[data-test="dashboard-funds-head-fundAccount"]').classes())
        .toEqual(expect.arrayContaining(['frozen', 'dashboard-panel__th']))
      expect(w.get('[data-test="dashboard-funds-head-fundAccount"]').classes()).not.toContain('frozen-last')
      expect(cell(row, 'funds', 'fundAccount').classes())
        .toEqual(expect.arrayContaining(['frozen', 'cell-text', 'dashboard-panel__cell-strong']))
      expect(cell(row, 'funds', 'fundAccount').classes()).not.toContain('frozen-last')
      expect((w.get('[data-test="dashboard-funds-head-fundAccount"]').element as HTMLElement).style
        .getPropertyValue('--frozen-column-offset')).toBe('')
      expect((cell(row, 'funds', 'fundAccount').element as HTMLElement).style
        .getPropertyValue('--frozen-column-offset')).toBe('')
      for (const key of FUNDS_KEYS) {
        expect(w.get(`[data-test="dashboard-funds-head-${key}"]`).classes()).not.toContain('frozen')
        expect(cell(row, 'funds', key).classes()).not.toContain('frozen')
      }
      w.unmount()
    })

    it('隐藏列真正不渲染（表头 / 数据行都没有该节点），对话框仍列出该列可勾回', async () => {
      const w = await mountWithRows()
      const row = w.get('[data-test="dashboard-order-row"]')

      await openSettings(w, 'orders')
      expect((bodyDom().get('[data-test="td-column-visible-price"]').element as HTMLInputElement).checked).toBe(true)
      await bodyDom().get('[data-test="td-column-visible-price"]').trigger('change')
      await nextTick()

      // 不是 display:none：节点本身不渲染
      expect(w.find('[data-test="dashboard-orders-head-price"]').exists()).toBe(false)
      expect(w.find('[data-test="dashboard-orders-cell-price"]').exists()).toBe(false)
      expect(headKeys(w, 'orders')).toEqual(ORDERS_KEYS_ADMIN.filter(key => key !== 'price'))
      expect(rowCellKeys(row, 'orders')).toEqual(ORDERS_KEYS_ADMIN.filter(key => key !== 'price'))
      // 对话框仍列出该列，否则用户再也勾不回来
      expect(bodyDom().find('[data-test="td-column-row-price"]').exists()).toBe(true)
      expect((bodyDom().get('[data-test="td-column-visible-price"]').element as HTMLInputElement).checked).toBe(false)
      expect(stateMap()['dashboard:orders']).toMatchObject({
        version: TABLE_COLUMN_STATE_VERSION,
        order: ORDERS_KEYS_ADMIN,
      })
      expect(stateMap()['dashboard:orders']!.visible).not.toContain('price')

      // 勾回：表头与数据行立即恢复，DOM 顺序与生效顺序一致
      await bodyDom().get('[data-test="td-column-visible-price"]').trigger('change')
      await nextTick()
      expect(headKeys(w, 'orders')).toEqual(ORDERS_KEYS_ADMIN)
      expect(rowCellKeys(row, 'orders')).toEqual(ORDERS_KEYS_ADMIN)
      await closeSettings()

      // 资金表：隐藏「状态」列后状态列不渲染（fund-status 钩子随之消失），可勾回
      await openSettings(w, 'funds')
      await bodyDom().get('[data-test="td-column-visible-status"]').trigger('change')
      await nextTick()
      expect(w.find('[data-test="dashboard-funds-head-status"]').exists()).toBe(false)
      expect(w.find('[data-test="dashboard-funds-cell-status"]').exists()).toBe(false)
      expect(w.find('[data-test="fund-status"]').exists()).toBe(false)
      expect(bodyDom().find('[data-test="td-column-row-status"]').exists()).toBe(true)
      await bodyDom().get('[data-test="td-column-visible-status"]').trigger('change')
      await nextTick()
      expect(w.find('[data-test="dashboard-funds-head-status"]').exists()).toBe(true)
      expect(fundRow(w, 'acc_a').find('[data-test="fund-status"]').exists()).toBe(true)
      await closeSettings()
      w.unmount()
    })

    it('空态 colspan = 当前可见列数（委托 admin 10 / 非 admin 9；资金 9；隐藏列递减，勾回递增）', async () => {
      const w = await mountDashboard()
      expect(w.get('[data-test="orders-empty"]').text()).toContain('暂无委托')
      expect(w.get('[data-test="fund-empty"]').text()).toBe('暂无资金数据')
      expect(w.get('[data-test="orders-empty"]').attributes('colspan')).toBe('10')
      expect(w.get('[data-test="fund-empty"]').attributes('colspan')).toBe('9')

      await openSettings(w, 'orders')
      await bodyDom().get('[data-test="td-column-visible-time"]').trigger('change')
      await nextTick()
      expect(w.get('[data-test="orders-empty"]').attributes('colspan')).toBe('9')
      await bodyDom().get('[data-test="td-column-visible-time"]').trigger('change')
      await nextTick()
      expect(w.get('[data-test="orders-empty"]').attributes('colspan')).toBe('10')
      await closeSettings()

      await openSettings(w, 'funds')
      await bodyDom().get('[data-test="td-column-visible-flow"]').trigger('change')
      await nextTick()
      expect(w.get('[data-test="fund-empty"]').attributes('colspan')).toBe('8')
      await bodyDom().get('[data-test="td-column-visible-flow"]').trigger('change')
      await nextTick()
      expect(w.get('[data-test="fund-empty"]').attributes('colspan')).toBe('9')
      await closeSettings()

      // 非 admin：可用列集合少了「操作」；空态 colspan 跟随 9
      useAuthStore().user!.role = 'user'
      await nextTick()
      expect(w.get('[data-test="orders-empty"]').attributes('colspan')).toBe('9')
      w.unmount()
    })

    it('上移 / 下移：对话框 / 表头 / 数据行 DOM 顺序同步（固定核心首列始终在最前且冻结）', async () => {
      const w = await mountWithRows()
      const row = w.get('[data-test="dashboard-order-row"]')
      await openSettings(w, 'orders')

      // 价格上移一位（与已成/总互换）
      await bodyDom().get('[data-test="td-column-up-price"]').trigger('click')
      await nextTick()
      const priceUp = [
        'source', 'account', 'direction', 'price', 'filled', 'avgPrice', 'time', 'status', 'action',
      ]
      expect(dialogColumnKeys()).toEqual(priceUp)
      expect(headKeys(w, 'orders')).toEqual(priceUp)
      expect(rowCellKeys(row, 'orders')).toEqual(priceUp)
      expect(allHeadKeys(w, 'orders')).toEqual(['orderContract', ...priceUp])
      expect(allRowCellKeys(row, 'orders')).toEqual(['orderContract', ...priceUp])

      // 下移回原位
      await bodyDom().get('[data-test="td-column-down-price"]').trigger('click')
      await nextTick()
      expect(dialogColumnKeys()).toEqual(ORDERS_KEYS_ADMIN)
      expect(headKeys(w, 'orders')).toEqual(ORDERS_KEYS_ADMIN)
      expect(rowCellKeys(row, 'orders')).toEqual(ORDERS_KEYS_ADMIN)

      // 账户上移到可调列首位：核心合约列仍在最前且冻结，可调列不冻结（无动态首列冻结）
      await bodyDom().get('[data-test="td-column-up-account"]').trigger('click')
      await nextTick()
      const accountFirst = [
        'account', 'source', 'direction', 'filled', 'price', 'avgPrice', 'time', 'status', 'action',
      ]
      expect(headKeys(w, 'orders')).toEqual(accountFirst)
      expect(rowCellKeys(row, 'orders')).toEqual(accountFirst)
      expect(allHeadKeys(w, 'orders')).toEqual(['orderContract', ...accountFirst])
      expect(w.get('[data-test="dashboard-orders-head-account"]').classes()).not.toContain('frozen')
      expect(cell(row, 'orders', 'account').classes()).not.toContain('frozen')
      expect(w.get('[data-test="dashboard-orders-head-orderContract"]').classes())
        .toEqual(expect.arrayContaining(['frozen', 'dashboard-panel__th']))
      expect(cell(row, 'orders', 'orderContract').classes()).toContain('frozen')

      // 下移恢复
      await bodyDom().get('[data-test="td-column-down-account"]').trigger('click')
      await nextTick()
      expect(headKeys(w, 'orders')).toEqual(ORDERS_KEYS_ADMIN)
      await closeSettings()

      // 资金表同样按生效顺序重排（权益上移到首位）：核心账户列仍在最前且冻结
      await openSettings(w, 'funds')
      await bodyDom().get('[data-test="td-column-up-balance"]').trigger('click')
      await nextTick()
      const fundsBalanceFirst = [
        'balance', 'status', 'available', 'frozen', 'margin', 'commission', 'withdraw', 'flow',
      ]
      expect(dialogColumnKeys()).toEqual(fundsBalanceFirst)
      expect(headKeys(w, 'funds')).toEqual(fundsBalanceFirst)
      const fundRowEl = fundRow(w, 'acc_a')
      expect(rowCellKeys(fundRowEl, 'funds')).toEqual(fundsBalanceFirst)
      expect(allHeadKeys(w, 'funds')).toEqual(['fundAccount', ...fundsBalanceFirst])
      expect(allRowCellKeys(fundRowEl, 'funds')).toEqual(['fundAccount', ...fundsBalanceFirst])
      expect(w.get('[data-test="dashboard-funds-head-balance"]').classes()).not.toContain('frozen')
      expect(cell(fundRowEl, 'funds', 'balance').classes()).not.toContain('frozen')
      expect(w.get('[data-test="dashboard-funds-head-fundAccount"]').classes())
        .toEqual(expect.arrayContaining(['frozen', 'dashboard-panel__th']))
      expect(cell(fundRowEl, 'funds', 'fundAccount').classes()).toContain('frozen')
      await closeSettings()
      w.unmount()
    })

    it('操作列排到可调列首位：始终渲染在固定核心列之后且不冻结（不再有下一列备选冻结）', async () => {
      const w = await mountWithRows()
      const row = w.get('[data-test="dashboard-order-row"]')
      await openSettings(w, 'orders')
      for (let i = 0; i < ORDERS_KEYS.length; i += 1) {
        await bodyDom().get('[data-test="td-column-up-action"]').trigger('click')
      }
      await nextTick()
      const actionFirst = ['action', ...ORDERS_KEYS]
      expect(headKeys(w, 'orders')).toEqual(actionFirst)
      expect(rowCellKeys(row, 'orders')).toEqual(actionFirst)
      expect(allHeadKeys(w, 'orders')).toEqual(['orderContract', ...actionFirst])
      expect(allRowCellKeys(row, 'orders')).toEqual(['orderContract', ...actionFirst])
      // 操作列排可调列首位也不冻结；核心合约列始终是唯一冻结首列
      expect(w.get('[data-test="dashboard-orders-head-action"]').classes())
        .toEqual(expect.arrayContaining(['dashboard-panel__op-col']))
      expect(w.get('[data-test="dashboard-orders-head-action"]').classes()).not.toContain('frozen')
      expect(cell(row, 'orders', 'action').classes()).toContain('dashboard-panel__op-col')
      expect(cell(row, 'orders', 'action').classes()).not.toContain('frozen')
      expect(w.get('[data-test="dashboard-orders-head-orderContract"]').classes())
        .toEqual(expect.arrayContaining(['frozen', 'dashboard-panel__th']))
      expect(cell(row, 'orders', 'orderContract').classes()).toContain('frozen')
      for (const key of ORDERS_KEYS) {
        expect(w.get(`[data-test="dashboard-orders-head-${key}"]`).classes()).not.toContain('frozen')
        expect(cell(row, 'orders', key).classes()).not.toContain('frozen')
      }

      // 操作列下移一位：仍在可调列内移动，不冻结；核心列不受影响
      await bodyDom().get('[data-test="td-column-down-action"]').trigger('click')
      await nextTick()
      expect(headKeys(w, 'orders')).toEqual([ORDERS_KEYS[0], 'action', ...ORDERS_KEYS.slice(1)])
      expect(allHeadKeys(w, 'orders'))
        .toEqual(['orderContract', ORDERS_KEYS[0], 'action', ...ORDERS_KEYS.slice(1)])
      expect(w.get('[data-test="dashboard-orders-head-orderContract"]').classes())
        .toEqual(expect.arrayContaining(['frozen', 'dashboard-panel__th']))
      expect(w.get('[data-test="dashboard-orders-head-action"]').classes()).not.toContain('frozen')
      expect(cell(row, 'orders', 'action').classes()).not.toContain('frozen')
      await closeSettings()
      w.unmount()
    })

    it('顺序与显隐持久化：重挂载后两表各自保持（dashboard:orders / dashboard:funds 分条）', async () => {
      const w = await mountWithRows()
      await openSettings(w, 'orders')
      await bodyDom().get('[data-test="td-column-visible-time"]').trigger('change')
      await bodyDom().get('[data-test="td-column-up-price"]').trigger('click')
      await nextTick()
      await closeSettings()
      await openSettings(w, 'funds')
      await bodyDom().get('[data-test="td-column-visible-margin"]').trigger('change')
      await nextTick()
      await closeSettings()

      const stored = stateMap()
      expect(stored['dashboard:orders']).toMatchObject({
        version: TABLE_COLUMN_STATE_VERSION,
        order: [
          'source', 'account', 'direction', 'price', 'filled', 'avgPrice', 'time', 'status', 'action',
        ],
      })
      expect(stored['dashboard:orders']!.visible).not.toContain('time')
      expect(stored['dashboard:funds']).toMatchObject({
        version: TABLE_COLUMN_STATE_VERSION,
        order: FUNDS_KEYS,
      })
      expect(stored['dashboard:funds']!.visible).not.toContain('margin')
      w.unmount()

      const refreshed = await mountWithRows()
      expect(headKeys(refreshed, 'orders')).toEqual([
        'source', 'account', 'direction', 'price', 'filled', 'avgPrice', 'status', 'action',
      ])
      expect(refreshed.find('[data-test="dashboard-orders-head-time"]').exists()).toBe(false)
      expect(headKeys(refreshed, 'funds')).toEqual(FUNDS_KEYS.filter(key => key !== 'margin'))
      refreshed.unmount()
    })

    it('列宽：表头 / 数据单元格同源；ArrowRight / ArrowLeft 微调 ±16px 并持久化；重置列宽保留顺序与显隐', async () => {
      const w = await mountWithRows()
      const orderRows = w.findAll('[data-test="dashboard-order-row"]')
      expect(orderRows).toHaveLength(2)
      const startWidth = pxOf(w.get('[data-test="dashboard-orders-head-price"]'))
      expect(startWidth).toBeGreaterThan(0)
      for (const orderRow of orderRows) {
        expect((cell(orderRow, 'orders', 'price').element as HTMLElement).style.width).toBe(`${startWidth}px`)
      }
      expect(w.get('[data-test="dashboard-orders-resize-price"]').attributes('aria-valuenow'))
        .toBe(String(startWidth))

      await w.get('[data-test="dashboard-orders-resize-price"]').trigger('keydown', { key: 'ArrowRight' })
      await nextTick()
      const wider = startWidth + COLUMN_WIDTH_STEP
      expect(pxOf(w.get('[data-test="dashboard-orders-head-price"]'))).toBe(wider)
      for (const orderRow of orderRows) {
        expect((cell(orderRow, 'orders', 'price').element as HTMLElement).style.width).toBe(`${wider}px`)
      }
      expect(w.get('[data-test="dashboard-orders-resize-price"]').attributes('aria-valuenow')).toBe(String(wider))
      expect(stateMap()['dashboard:orders']!.widths).toEqual({ price: wider })

      await w.get('[data-test="dashboard-orders-resize-price"]').trigger('keydown', { key: 'ArrowLeft' })
      await nextTick()
      expect(pxOf(w.get('[data-test="dashboard-orders-head-price"]'))).toBe(startWidth)
      expect(stateMap()['dashboard:orders']!.widths).toEqual({ price: startWidth })

      // 再加宽 + 隐藏「时间」+ 价格上移：重置列宽只清宽度覆盖，顺序 / 显隐保留
      await w.get('[data-test="dashboard-orders-resize-price"]').trigger('keydown', { key: 'ArrowRight' })
      await nextTick()
      await openSettings(w, 'orders')
      await bodyDom().get('[data-test="td-column-visible-time"]').trigger('change')
      await bodyDom().get('[data-test="td-column-up-price"]').trigger('click')
      await nextTick()
      const movedOrder = [
        'source', 'account', 'direction', 'price', 'filled', 'avgPrice', 'time', 'status', 'action',
      ]
      const movedVisible = movedOrder.filter(key => key !== 'time')
      expect(bodyDom().get('[data-test="td-column-reset-widths"]').attributes('disabled')).toBeUndefined()
      await bodyDom().get('[data-test="td-column-reset-widths"]').trigger('click')
      await nextTick()

      expect(pxOf(w.get('[data-test="dashboard-orders-head-price"]'))).toBe(startWidth)
      for (const orderRow of orderRows) {
        expect((cell(orderRow, 'orders', 'price').element as HTMLElement).style.width).toBe(`${startWidth}px`)
      }
      expect(headKeys(w, 'orders')).toEqual(movedVisible)
      expect(w.find('[data-test="dashboard-orders-head-time"]').exists()).toBe(false)
      expect(bodyDom().get('[data-test="td-column-reset-widths"]').attributes('disabled')).toBeDefined()
      expect(stateMap()['dashboard:orders']).toMatchObject({
        order: movedOrder,
        visible: movedVisible,
        widths: {},
      })
      await closeSettings()

      // 资金表列宽独立持久化（不串到委托表）
      const fundRows = w.findAll('[data-test="fund-row"]')
      expect(fundRows).toHaveLength(2)
      const balanceStart = pxOf(w.get('[data-test="dashboard-funds-head-balance"]'))
      await w.get('[data-test="dashboard-funds-resize-balance"]').trigger('keydown', { key: 'ArrowRight' })
      await nextTick()
      expect(pxOf(w.get('[data-test="dashboard-funds-head-balance"]'))).toBe(balanceStart + COLUMN_WIDTH_STEP)
      for (const fundRowEl of fundRows) {
        expect((cell(fundRowEl, 'funds', 'balance').element as HTMLElement).style.width)
          .toBe(`${balanceStart + COLUMN_WIDTH_STEP}px`)
      }
      expect(stateMap()['dashboard:funds']!.widths).toEqual({ balance: balanceStart + COLUMN_WIDTH_STEP })
      expect(stateMap()['dashboard:orders']!.widths).toEqual({})
      w.unmount()
    })

    it('恢复默认：直接执行（仍只有 1 个对话框）+ toast 撤销可恢复顺序 / 显隐 / 列宽快照', async () => {
      const w = await mountWithRows()
      const orderRows = w.findAll('[data-test="dashboard-order-row"]')
      expect(orderRows).toHaveLength(2)
      const defaultPriceWidth = pxOf(w.get('[data-test="dashboard-orders-head-price"]'))

      await w.get('[data-test="dashboard-orders-resize-price"]').trigger('keydown', { key: 'ArrowRight' })
      await nextTick()
      const widerPriceWidth = defaultPriceWidth + COLUMN_WIDTH_STEP
      for (const orderRow of orderRows) {
        expect((cell(orderRow, 'orders', 'price').element as HTMLElement).style.width).toBe(`${widerPriceWidth}px`)
      }

      await openSettings(w, 'orders')
      await bodyDom().get('[data-test="td-column-visible-time"]').trigger('change')
      await bodyDom().get('[data-test="td-column-up-price"]').trigger('click')
      await nextTick()
      const previousOrder = [
        'source', 'account', 'direction', 'price', 'filled', 'avgPrice', 'time', 'status', 'action',
      ]
      const previousVisible = previousOrder.filter(key => key !== 'time')
      expect(dialogColumnKeys()).toEqual(previousOrder)

      await bodyDom().get('[data-test="td-column-restore-defaults"]').trigger('click')
      await nextTick()

      // 直接执行：没有二次确认层（仍只有这一层对话框），状态已回默认
      expect(bodyDom().findAll('[role="dialog"]')).toHaveLength(1)
      expect(dialogColumnKeys()).toEqual(ORDERS_KEYS_ADMIN)
      expect(headKeys(w, 'orders')).toEqual(ORDERS_KEYS_ADMIN)
      expect(w.find('[data-test="dashboard-orders-head-time"]').exists()).toBe(true)
      expect(pxOf(w.get('[data-test="dashboard-orders-head-price"]'))).toBe(defaultPriceWidth)
      for (const orderRow of orderRows) {
        expect((cell(orderRow, 'orders', 'price').element as HTMLElement).style.width).toBe(`${defaultPriceWidth}px`)
      }
      expect(stateMap()['dashboard:orders']).toMatchObject({
        version: TABLE_COLUMN_STATE_VERSION,
        order: ORDERS_KEYS_ADMIN,
        visible: ORDERS_KEYS_ADMIN,
        widths: {},
      })

      // toast 回执 + 动作按钮「撤销」
      const toast = useToastStore()
      expect(toast.items).toHaveLength(1)
      const item = toast.items[0]!
      expect(item.message).toBe('已恢复默认列设置')
      expect(item.action?.label).toBe('撤销')

      // 撤销 = 恢复前完整状态原样写回（顺序 / 显隐 / 列宽同一份快照）
      toast.runAction(item.id)
      await nextTick()
      expect(dialogColumnKeys()).toEqual(previousOrder)
      expect(headKeys(w, 'orders')).toEqual(previousVisible)
      expect(w.find('[data-test="dashboard-orders-head-time"]').exists()).toBe(false)
      expect(pxOf(w.get('[data-test="dashboard-orders-head-price"]'))).toBe(widerPriceWidth)
      for (const orderRow of orderRows) {
        expect((cell(orderRow, 'orders', 'price').element as HTMLElement).style.width).toBe(`${widerPriceWidth}px`)
      }
      expect(stateMap()['dashboard:orders']).toMatchObject({
        order: previousOrder,
        visible: previousVisible,
        widths: { price: widerPriceWidth },
      })
      expect(toast.items).toHaveLength(0)
      await closeSettings()
      w.unmount()
    })

    it('资金表恢复默认 + 撤销：直接执行并回到恢复前的顺序 / 显隐 / 列宽', async () => {
      vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
        account({ account_id: 'acc_a' }),
      ]))
      const w = await mountDashboard()
      const defaultBalanceWidth = pxOf(w.get('[data-test="dashboard-funds-head-balance"]'))
      await w.get('[data-test="dashboard-funds-resize-balance"]').trigger('keydown', { key: 'ArrowRight' })
      await nextTick()
      const widerBalanceWidth = defaultBalanceWidth + COLUMN_WIDTH_STEP
      expect(pxOf(w.get('[data-test="dashboard-funds-head-balance"]'))).toBe(widerBalanceWidth)
      await openSettings(w, 'funds')
      await bodyDom().get('[data-test="td-column-visible-flow"]').trigger('change')
      await bodyDom().get('[data-test="td-column-up-balance"]').trigger('click')
      await nextTick()
      const previousOrder = [
        'balance', 'status', 'available', 'frozen', 'margin', 'commission', 'withdraw', 'flow',
      ]
      const previousVisible = previousOrder.filter(key => key !== 'flow')
      expect(dialogColumnKeys()).toEqual(previousOrder)

      await bodyDom().get('[data-test="td-column-restore-defaults"]').trigger('click')
      await nextTick()
      expect(bodyDom().findAll('[role="dialog"]')).toHaveLength(1)
      expect(dialogColumnKeys()).toEqual(FUNDS_KEYS)
      expect(headKeys(w, 'funds')).toEqual(FUNDS_KEYS)
      expect(pxOf(w.get('[data-test="dashboard-funds-head-balance"]'))).toBe(defaultBalanceWidth)
      expect(stateMap()['dashboard:funds']).toMatchObject({
        version: TABLE_COLUMN_STATE_VERSION,
        order: FUNDS_KEYS,
        visible: FUNDS_KEYS,
        widths: {},
      })

      const toast = useToastStore()
      expect(toast.items).toHaveLength(1)
      const item = toast.items[0]!
      expect(item.message).toBe('已恢复默认列设置')
      expect(item.action?.label).toBe('撤销')
      toast.runAction(item.id)
      await nextTick()
      expect(dialogColumnKeys()).toEqual(previousOrder)
      expect(headKeys(w, 'funds')).toEqual(previousVisible)
      expect(w.find('[data-test="dashboard-funds-head-flow"]').exists()).toBe(false)
      expect(pxOf(w.get('[data-test="dashboard-funds-head-balance"]'))).toBe(widerBalanceWidth)
      expect(stateMap()['dashboard:funds']).toMatchObject({
        order: previousOrder,
        visible: previousVisible,
        widths: { balance: widerBalanceWidth },
      })
      expect(toast.items).toHaveLength(0)
      await closeSettings()
      w.unmount()
    })

    it('无登录用户：不发偏好 GET/PUT，写无后缀键；两表分条互不干扰且不碰 trading-data:*（五表）', async () => {
      // 预置交易数据页五表（委托 / 成交 / 持仓 / 资金 / 转账流水）的偏好条目：
      // 仪表盘挂载 / 操作不得改写它们，也不得在任何一条里混入 dashboard:* 状态
      const tradingEntries: Record<string, Record<string, unknown>> = {
        'trading-data:orders': {
          version: TABLE_COLUMN_STATE_VERSION,
          order: ['date', 'time'],
          visible: ['date'],
          widths: { date: 240 },
        },
        'trading-data:trades': {
          version: TABLE_COLUMN_STATE_VERSION,
          order: ['date', 'time'],
          visible: ['date', 'time'],
          widths: { time: 120 },
        },
        'trading-data:positions': {
          version: TABLE_COLUMN_STATE_VERSION,
          order: ['account', 'instrument'],
          visible: ['account', 'instrument'],
          widths: {},
        },
        'trading-data:funds': {
          version: TABLE_COLUMN_STATE_VERSION,
          order: ['date', 'account'],
          visible: ['account'],
          widths: { account: 160 },
        },
        'trading-data:transfers': {
          version: TABLE_COLUMN_STATE_VERSION,
          order: ['time', 'amount'],
          visible: ['time'],
          widths: {},
        },
      }
      localStorage.setItem(TABLE_COLUMN_STATE_STORAGE_KEY, JSON.stringify(tradingEntries))
      const w = await mountWithRows()
      await flushPromises()
      expect(userPreferencesApi.get).not.toHaveBeenCalled()

      await openSettings(w, 'orders')
      await bodyDom().get('[data-test="td-column-visible-source"]').trigger('change')
      await bodyDom().get('[data-test="td-column-up-price"]').trigger('click')
      await nextTick()
      await closeSettings()
      const ordersEntry = stateMap()['dashboard:orders']
      expect(ordersEntry).toMatchObject({
        version: TABLE_COLUMN_STATE_VERSION,
        order: [
          'source', 'account', 'direction', 'price', 'filled', 'avgPrice', 'time', 'status', 'action',
        ],
      })
      expect(ordersEntry!.visible).not.toContain('source')
      expect(stateMap()).not.toHaveProperty('dashboard:funds')

      await openSettings(w, 'funds')
      await bodyDom().get('[data-test="td-column-visible-margin"]').trigger('change')
      await bodyDom().get('[data-test="td-column-up-balance"]').trigger('click')
      await nextTick()
      await closeSettings()
      await flushPromises()
      expect(userPreferencesApi.put).not.toHaveBeenCalled()

      const map = stateMap()
      // 两表各写各的条：funds 操作不影响已落盘的 orders 条，反之亦然
      for (const [pageId, expected] of Object.entries(tradingEntries)) {
        expect(map[pageId], `仪表盘操作改写了 ${pageId}`).toEqual(expected)
      }
      expect(map['dashboard:orders']).toEqual(ordersEntry)
      expect(map['dashboard:funds']).toMatchObject({
        version: TABLE_COLUMN_STATE_VERSION,
        order: ['balance', 'status', 'available', 'frozen', 'margin', 'commission', 'withdraw', 'flow'],
      })
      expect(map['dashboard:funds']!.visible).not.toContain('margin')
      // 整份键里只有两表各自的条 + 预置的五条 trading-data 条（既不新增也不改写交易数据页偏好）
      expect(Object.keys(map).sort()).toEqual([
        'dashboard:funds', 'dashboard:orders',
        'trading-data:funds', 'trading-data:orders', 'trading-data:positions',
        'trading-data:trades', 'trading-data:transfers',
      ])
      // 无登录用户：不写按用户命名空间的键（无后缀键 = 唯一存储）
      expect(localStorage.getItem(`${TABLE_COLUMN_STATE_STORAGE_KEY}:7`)).toBeNull()
      w.unmount()
    })

    it('登录用户同步（委托表）：GET hydrate 应用远端顺序 / 显隐并保留本地列宽，回声不 PUT；修改只上行 order / visible', async () => {
      loginAs(7)
      const remoteOrder = [
        'price', 'source', 'account', 'direction', 'filled', 'avgPrice', 'time', 'status', 'action',
      ]
      const remoteVisible = remoteOrder.filter(key => key !== 'time')
      // 本地已有列宽覆盖（列宽仅本地：hydrate 合并远端顺序 / 显隐时不得清掉）
      localStorage.setItem(`${TABLE_COLUMN_STATE_STORAGE_KEY}:7`, JSON.stringify({
        'dashboard:orders': {
          version: TABLE_COLUMN_STATE_VERSION,
          order: ORDERS_KEYS_ADMIN,
          visible: ORDERS_KEYS_ADMIN,
          widths: { price: 142 },
        },
      }))
      mockRemote({ 'dashboard:orders': { order: remoteOrder, visible: remoteVisible } })
      const w = await mountWithRows()
      await flushPromises()
      await nextTick()

      expect(userPreferencesApi.get).toHaveBeenCalled()
      // 远端顺序 / 显隐生效（经 hydrate 同一套规范化）
      expect(headKeys(w, 'orders')).toEqual(remoteVisible)
      expect(w.find('[data-test="dashboard-orders-head-time"]').exists()).toBe(false)
      // #1232：固定核心首列「合约」始终在最前且冻结；远端顺序只作用于可调列
      expect(allHeadKeys(w, 'orders')[0]).toBe('orderContract')
      expect(w.get('[data-test="dashboard-orders-head-orderContract"]').classes())
        .toEqual(expect.arrayContaining(['frozen', 'dashboard-panel__th']))
      expect(w.get('[data-test="dashboard-orders-head-price"]').classes()).not.toContain('frozen')
      // 本地列宽保留（远端只下发 order / visible）
      expect(pxOf(w.get('[data-test="dashboard-orders-head-price"]'))).toBe(142)
      expect((cell(w.get('[data-test="dashboard-order-row"]'), 'orders', 'price').element as HTMLElement).style.width)
        .toBe('142px')
      // hydrate 回声只写本地，不回写远端
      expect(userPreferencesApi.put).not.toHaveBeenCalled()
      expect(stateMap(':7')['dashboard:orders']).toMatchObject({
        version: TABLE_COLUMN_STATE_VERSION,
        order: remoteOrder,
        visible: remoteVisible,
        widths: { price: 142 },
      })
      expect(stateMap()['dashboard:orders']).toBeUndefined()

      // 上移「策略ID」列：只上行 order / visible，不含 widths
      await openSettings(w, 'orders')
      await bodyDom().get('[data-test="td-column-up-source"]').trigger('click')
      await flushPromises()
      const movedOrder = ['source', 'price', ...remoteOrder.slice(2)]
      const movedVisible = movedOrder.filter(key => remoteVisible.includes(key))
      expect(userPreferencesApi.put).toHaveBeenCalledTimes(1)
      const [key, patch] = vi.mocked(userPreferencesApi.put).mock.calls[0] as [string, Record<string, unknown>]
      expect(key).toBe('table-column-state')
      expect(patch).toEqual({ 'dashboard:orders': { order: movedOrder, visible: movedVisible } })
      expect(JSON.stringify(patch)).not.toContain('widths')
      expect(stateMap(':7')['dashboard:orders']).toMatchObject({
        order: movedOrder,
        visible: movedVisible,
        widths: { price: 142 },
      })

      // 仅列宽微调：只改本地，不上行（列宽仅本地）
      vi.mocked(userPreferencesApi.put).mockClear()
      await closeSettings()
      await w.get('[data-test="dashboard-orders-resize-price"]').trigger('keydown', { key: 'ArrowRight' })
      await flushPromises()
      expect(userPreferencesApi.put).not.toHaveBeenCalled()
      expect((stateMap(':7')['dashboard:orders']!.widths as Record<string, number>).price)
        .toBe(142 + COLUMN_WIDTH_STEP)
      w.unmount()
    })

    it('登录用户同步（资金表）：远端顺序 / 显隐生效，修改只上行 dashboard:funds 的 order / visible', async () => {
      loginAs(7)
      const remoteOrder = [
        'balance', 'status', 'available', 'frozen', 'margin', 'commission', 'withdraw', 'flow',
      ]
      const remoteVisible = remoteOrder.filter(key => key !== 'flow')
      mockRemote({ 'dashboard:funds': { order: remoteOrder, visible: remoteVisible } })
      vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
        account({ account_id: 'acc_a' }),
      ]))
      const w = await mountDashboard()
      await flushPromises()
      await nextTick()

      expect(headKeys(w, 'funds')).toEqual(remoteVisible)
      expect(w.find('[data-test="dashboard-funds-head-flow"]').exists()).toBe(false)
      // 委托表没有远端条目 → 仍为默认（两表互不串台）
      expect(headKeys(w, 'orders')).toEqual(ORDERS_KEYS_ADMIN)
      expect(userPreferencesApi.put).not.toHaveBeenCalled()

      await openSettings(w, 'funds')
      await bodyDom().get('[data-test="td-column-visible-frozen"]').trigger('change')
      await flushPromises()
      const movedVisible = remoteVisible.filter(key => key !== 'frozen')
      expect(userPreferencesApi.put).toHaveBeenCalledTimes(1)
      const [key, patch] = vi.mocked(userPreferencesApi.put).mock.calls[0] as [string, Record<string, unknown>]
      expect(key).toBe('table-column-state')
      expect(patch).toEqual({ 'dashboard:funds': { order: remoteOrder, visible: movedVisible } })
      expect(JSON.stringify(patch)).not.toContain('widths')
      expect(stateMap(':7')['dashboard:orders']).toBeUndefined()
      expect(stateMap(':7')['dashboard:funds']).toMatchObject({
        order: remoteOrder,
        visible: movedVisible,
      })
      await closeSettings()
      w.unmount()
    })

    it('非 admin 挂载：默认 8 个可调列（无操作列）+ 固定核心首列，对话框 / 表头 / 数据行都没有 action', async () => {
      useAuthStore().user!.role = 'user'
      const w = await mountWithRows()
      expect(headKeys(w, 'orders')).toEqual(ORDERS_KEYS)
      expect(headLabels(w, 'orders')).toEqual(ORDERS_LABELS)
      const row = w.get('[data-test="dashboard-order-row"]')
      expect(rowCellKeys(row, 'orders')).toEqual(ORDERS_KEYS)
      expect(w.find('[data-test="dashboard-orders-head-action"]').exists()).toBe(false)
      expect(w.find('[data-test="dashboard-orders-cell-action"]').exists()).toBe(false)
      await openSettings(w, 'orders')
      expect(dialogColumnKeys()).toEqual(ORDERS_KEYS)
      expect(dialogColumnLabels()).toEqual(ORDERS_LABELS)
      expect(bodyDom().find('[data-test="td-column-row-action"]').exists()).toBe(false)
      await closeSettings()
      w.unmount()
    })

    it('admin / 非 admin 运行期切换：「操作」列随可用列集合动态出现 / 消失（对话框 / 表头 / 数据行）', async () => {
      const w = await mountWithRows()
      const row = w.get('[data-test="dashboard-order-row"]')
      expect(headKeys(w, 'orders')).toEqual(ORDERS_KEYS_ADMIN)
      expect(w.get('[data-test="dashboard-orders-head-action"]').classes()).toContain('dashboard-panel__op-col')
      expect(cell(row, 'orders', 'action').classes()).toContain('dashboard-panel__op-col')
      expect(cell(row, 'orders', 'action').find('[data-test="dashboard-order-cancel-entry"]').exists()).toBe(true)
      await openSettings(w, 'orders')
      expect(dialogColumnKeys()).toEqual(ORDERS_KEYS_ADMIN)
      expect(dialogColumnLabels()).toEqual(ORDERS_LABELS_ADMIN)
      await closeSettings()

      // admin → user：操作列从可用列集合与渲染中消失
      useAuthStore().user!.role = 'user'
      await nextTick()
      expect(headKeys(w, 'orders')).toEqual(ORDERS_KEYS)
      expect(rowCellKeys(row, 'orders')).toEqual(ORDERS_KEYS)
      expect(w.find('[data-test="dashboard-orders-head-action"]').exists()).toBe(false)
      expect(w.find('[data-test="dashboard-orders-cell-action"]').exists()).toBe(false)
      expect(w.find('[data-test="dashboard-order-cancel-entry"]').exists()).toBe(false)
      expect(w.findAll('.dashboard-panel--orders .dashboard-panel__op-col')).toHaveLength(0)
      await openSettings(w, 'orders')
      expect(dialogColumnKeys()).toEqual(ORDERS_KEYS)
      expect(bodyDom().find('[data-test="td-column-row-action"]').exists()).toBe(false)
      await closeSettings()

      // user → admin：操作列重新进入可用列集合（追加末位）并渲染
      useAuthStore().user!.role = 'admin'
      await nextTick()
      expect(headKeys(w, 'orders')).toEqual(ORDERS_KEYS_ADMIN)
      expect(rowCellKeys(row, 'orders')).toEqual(ORDERS_KEYS_ADMIN)
      expect(w.find('[data-test="dashboard-orders-head-action"]').exists()).toBe(true)
      expect(cell(row, 'orders', 'action').find('[data-test="dashboard-order-cancel-entry"]').exists()).toBe(true)
      await openSettings(w, 'orders')
      expect(dialogColumnKeys()).toEqual(ORDERS_KEYS_ADMIN)
      await closeSettings()
      w.unmount()
    })

    it('委托既有行为不回归：状态图标 / 仅挂单 / 聚合数 / 行 title，隐藏重排后双击与 Enter 撤单仍可用', async () => {
      vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
        order({ order_id: 42, instrument_id: 'rb2601', status: 'NotTraded', sort_key: '002' }),
        order({ order_id: 43, instrument_id: 'ag2602', status: 'AllTraded', volume_traded: 10, sort_key: '001' }),
      ]))
      const w = await mountDashboard()
      const initialRows = w.findAll('[data-test="dashboard-order-row"]')
      expect(initialRows).toHaveLength(2)
      // sort_key 降序：42 在前（挂单），43 在后（终态）
      expect(cell(initialRows[0]!, 'orders', 'orderContract').find('.order-status-icon--pending').exists()).toBe(true)
      expect(cell(initialRows[1]!, 'orders', 'orderContract').find('.order-status-icon--filled').exists()).toBe(true)
      expect(initialRows[0]!.attributes('title')).toBe('双击或按 Enter 撤单')
      expect(initialRows[0]!.attributes('tabindex')).toBe('0')
      expect(initialRows[1]!.attributes('title')).toBeUndefined()
      expect(initialRows[1]!.attributes('tabindex')).toBeUndefined()
      expect(w.get('[data-test="orders-aggregate"]').text()).toBe('1/2 笔')

      // 仅挂单过滤仍生效：只剩挂单行，聚合数仍是全量口径
      const pendingOnly = w.get('.dashboard-panel--orders .dashboard-panel__tools input[type="checkbox"]')
      await pendingOnly.setValue(true)
      expect(w.findAll('[data-test="dashboard-order-row"]')).toHaveLength(1)
      expect(w.get('[data-test="orders-aggregate"]').text()).toBe('1/2 笔')
      await pendingOnly.setValue(false)
      expect(w.findAll('[data-test="dashboard-order-row"]')).toHaveLength(2)

      // 隐藏「策略ID」+ 价格上移后：title / 操作入口保持，双击与 Enter 仍打开撤单对话框
      await openSettings(w, 'orders')
      await bodyDom().get('[data-test="td-column-visible-source"]').trigger('change')
      await bodyDom().get('[data-test="td-column-up-price"]').trigger('click')
      await nextTick()
      await closeSettings()

      const pendingRow = w.findAll('[data-test="dashboard-order-row"]')[0]!
      const terminalRow = w.findAll('[data-test="dashboard-order-row"]')[1]!
      expect(pendingRow.attributes('title')).toBe('双击或按 Enter 撤单')
      expect(pendingRow.attributes('tabindex')).toBe('0')
      expect(cell(pendingRow, 'orders', 'action').find('[data-test="dashboard-order-cancel-entry"]').exists()).toBe(true)
      // 终态行仍无 title / tabindex / 撤单按钮（隐藏重排不改变可撤判定）
      expect(terminalRow.attributes('title')).toBeUndefined()
      expect(terminalRow.attributes('tabindex')).toBeUndefined()
      expect(terminalRow.find('[data-test="dashboard-order-cancel-entry"]').exists()).toBe(false)
      await pendingRow.trigger('dblclick')
      await flushPromises()
      expect(bodyDom().find('[data-test="cancel-order-submit"]').exists()).toBe(true)
      await bodyDom().get('[data-test="cancel-order-close"]').trigger('click')
      await nextTick()
      expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)

      const enterRow = w.findAll('[data-test="dashboard-order-row"]')[0]!
      await enterRow.trigger('keydown', { key: 'Enter' })
      await flushPromises()
      expect(bodyDom().find('[data-test="cancel-order-submit"]').exists()).toBe(true)
      await bodyDom().get('[data-test="cancel-order-close"]').trigger('click')
      await nextTick()
      expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)
      w.unmount()
    })

    it('资金既有行为不回归：状态列 / 账户展示名 / 离线行保持，data-test 单元格钩子与隐藏列联动', async () => {
      vi.mocked(tdApi.listAccounts).mockResolvedValue({
        available: true,
        accounts: [
          { account_id: 'acc_a', account_name: '主账户', gateway: 'dztd_ctp', enabled: true },
          { account_id: 'acc_offline', account_name: '', gateway: 'dztd_ctp', enabled: true },
        ],
      })
      vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse(
        [
          account({ account_id: 'acc_a' }),
          account({ account_id: 'acc_offline', date: '20260807', seq: 11 }),
        ],
        { online_accounts: ['acc_a'] },
      ))
      applyTdAccountState('acc_a', 'Ready')
      useProgressStore().applyProgress('acc_a', { min: 0, max: 10, current: 10 })
      applyTdAccountState('acc_offline', 'Disconnected')
      const w = await mountDashboard()

      const online = fundRow(w, 'acc_a')
      expect(cell(online, 'funds', 'fundAccount').text()).toBe('主账户')
      expect(cell(online, 'funds', 'fundAccount').attributes('title')).toBe('acc_a')
      const statusCell = cell(online, 'funds', 'status')
      expect(statusCell.find('[data-test="fund-status"]').classes()).toContain('ds-status--done')
      expect(statusCell.find('.ds-status__text').text()).toBe('已登录')
      expect(online.classes()).not.toContain('dashboard-row--offline')
      expect(fundRow(w, 'acc_offline').classes()).toContain('dashboard-row--offline')
      // #1121 资金标题行批量刷新入口仍在（列定制不影响标题行）
      expect(w.find('[data-test="fund-refresh-all"]').exists()).toBe(true)

      // 隐藏状态列：状态列节点不渲染（行内不再有 fund-status），对话框仍可勾回
      await openSettings(w, 'funds')
      await bodyDom().get('[data-test="td-column-visible-status"]').trigger('change')
      await nextTick()
      expect(w.find('[data-test="dashboard-funds-head-status"]').exists()).toBe(false)
      expect(w.find('[data-test="dashboard-funds-cell-status"]').exists()).toBe(false)
      expect(w.find('[data-test="fund-status"]').exists()).toBe(false)
      expect(bodyDom().find('[data-test="td-column-row-status"]').exists()).toBe(true)
      await bodyDom().get('[data-test="td-column-visible-status"]').trigger('change')
      await nextTick()
      expect(cell(fundRow(w, 'acc_a'), 'funds', 'status').find('[data-test="fund-status"]').exists()).toBe(true)
      await closeSettings()
      w.unmount()
    })

    it('持仓表已接入列定制（#1177）：三表各有「列」入口；持仓可调列带锚点与共享手柄，其余三面板仍无；默认表头仍为 6 / 5', async () => {
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([position()]))
      vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([order({ order_id: 42 })]))
      vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([account()]))
      const w = await mountDashboard()

      // 全页只有委托 / 资金 / 持仓三表有「列」入口
      const settingsButtons = w.findAll('[data-test$="open-column-settings"]')
      expect(settingsButtons.map(button => button.attributes('data-test')).sort()).toEqual([
        'dashboard-funds-open-column-settings',
        'dashboard-orders-open-column-settings',
        'dashboard-positions-open-column-settings',
      ])
      for (const panel of ['market', 'strategy', 'messages']) {
        const el = w.get(`.dashboard-panel--${panel}`)
        expect(el.find('[data-test$="open-column-settings"]').exists()).toBe(false)
        expect(el.find('.ds-col-resizer').exists()).toBe(false)
      }

      const positionPanel = w.get('.dashboard-panel--position')
      expect(positionPanel.findAll('thead th')).toHaveLength(6)
      // #1231：固定核心 4 列与可调「账户」列都带 dashboard-panel__th 锚点 + 共享手柄；仅操作列无锚点 / 手柄
      const anchoredHeads = positionPanel.findAll('thead th.dashboard-panel__th')
      expect(anchoredHeads).toHaveLength(5)
      for (const key of ['instrument', 'diff', 'accountNet', 'strategyNet', 'account']) {
        const th = positionPanel.get(`thead th[data-test="dashboard-positions-head-${key}"]`)
        expect(th.classes()).toContain('dashboard-panel__th')
        expect(th.findAll('.ds-col-resizer')).toHaveLength(1)
        expect(th.find(`[data-test="dashboard-positions-resize-${key}"]`).exists()).toBe(true)
      }
      const unanchoredHeads = positionPanel.findAll('thead th').filter(th => !th.classes().includes('dashboard-panel__th'))
      expect(unanchoredHeads).toHaveLength(1)
      expect(unanchoredHeads[0]!.classes()).toContain('dashboard-panel__op-col')
      expect(unanchoredHeads[0]!.find('.ds-col-resizer').exists()).toBe(false)
      expect(positionPanel.findAll('th.dashboard-panel__op-col')).toHaveLength(1)
      w.unmount()

      // 非 admin：持仓表头 5 列、无操作列；列设置入口与共享手柄（核心 4 + 账户 = 5）
      useAuthStore().user!.role = 'user'
      const w2 = await mountDashboard()
      const positionPanel2 = w2.get('.dashboard-panel--position')
      expect(positionPanel2.findAll('thead th')).toHaveLength(5)
      expect(positionPanel2.findAll('th.dashboard-panel__op-col')).toHaveLength(0)
      expect(positionPanel2.findAll('.ds-col-resizer')).toHaveLength(5)
      expect(w2.findAll('[data-test$="open-column-settings"]')).toHaveLength(3)
      w2.unmount()
    })

    // ===== #1175：资金 / 委托两表接入共享列宽引擎（内容自适应 + 上限省略 + 覆盖 + 双击重置）=====
    describe('#1175 共享列宽引擎接入（资金 / 委托两表）', () => {
      it('内容自适应默认宽度：表头 + 已加载行最宽值 + 显式 minWidth（资金 / 委托两表各自测量）', async () => {
        const w = await mountWithRows()

        // 委托（两行：rb2601 / ag2602；价格 3500.0；时间 10:00:00）；#1232 合约是固定核心首列
        // 合约测量含状态图标占位：'◷  rb2601' / '✓  ag2602' 各 77px → 77 + 24
        expect(headWidth(w, 'orders', 'orderContract'))
          .toBe(expectedAdaptiveWidth('合约', ['◷  rb2601', '✓  ag2602']))
        expect(headWidth(w, 'orders', 'orderContract')).toBe(77 + 24)
        expect(headWidth(w, 'orders', 'source')).toBe(expectedAdaptiveWidth('策略ID', ['/manual', '/manual']))
        expect(headWidth(w, 'orders', 'source')).toBe(56 + 24)
        expect(headWidth(w, 'orders', 'price')).toBe(expectedAdaptiveWidth('价格', ['3500.0']))
        expect(headWidth(w, 'orders', 'price')).toBe(48 + 24)
        expect(headWidth(w, 'orders', 'time')).toBe(expectedAdaptiveWidth('时间', ['10:00:00']))
        expect(headWidth(w, 'orders', 'time')).toBe(64 + 24)
        expect(headWidth(w, 'orders', 'status'))
          .toBe(expectedAdaptiveWidth('状态', ['未成交', '全部成交'], 64))
        expect(headWidth(w, 'orders', 'status')).toBe(88)

        // 资金（两行 acc_a / acc_b；权益 1,234,567.89；出入金「入 +50,000.00 / 出 -1,234.50」）；#1232 账户是固定核心首列
        const flowText = '入 +50,000.00 / 出 -1,234.50'
        expect(headWidth(w, 'funds', 'fundAccount'))
          .toBe(expectedAdaptiveWidth('账户', ['acc_a', 'acc_b'], 0, SORT_HEADER_EXTRA_WIDTH))
        expect(headWidth(w, 'funds', 'fundAccount')).toBe(64)
        expect(headWidth(w, 'funds', 'status'))
          .toBe(expectedAdaptiveWidth('状态', ['未启动', '未启动'], 64, SORT_HEADER_EXTRA_WIDTH))
        expect(headWidth(w, 'funds', 'status')).toBe(88)
        expect(headWidth(w, 'funds', 'balance'))
          .toBe(expectedAdaptiveWidth('权益', ['1,234,567.89', '1,234,567.89'], 0, SORT_HEADER_EXTRA_WIDTH))
        expect(headWidth(w, 'funds', 'balance')).toBe(96 + 24)
        expect(headWidth(w, 'funds', 'flow'))
          .toBe(expectedAdaptiveWidth('出入金', [flowText, flowText], 0, SORT_HEADER_EXTRA_WIDTH))
        expect(headWidth(w, 'funds', 'flow')).toBe(218 + 24)

        // 所有默认宽度（含固定核心首列）都落在自适应区间 64–640
        for (const key of FUND_HEAD_KEYS) {
          const width = headWidth(w, 'funds', key)
          expect(width, `funds/${key}`).toBeGreaterThanOrEqual(64)
          expect(width, `funds/${key}`).toBeLessThanOrEqual(640)
        }
        for (const key of ORDER_HEAD_KEYS_ADMIN) {
          const width = headWidth(w, 'orders', key)
          expect(width, `orders/${key}`).toBeGreaterThanOrEqual(64)
          expect(width, `orders/${key}`).toBeLessThanOrEqual(640)
        }
        w.unmount()
      })

      it('内容长值把列撑宽（未封顶时按最宽行 + 24）', async () => {
        vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
          order({ order_id: 42, instrument_id: 'rb2601', strategy_id: 'x'.repeat(30), status: 'NotTraded' }),
        ]))
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([]))
        const w = await mountDashboard()

        // 策略ID列：行值 30 字符 = 240 > 表头 42 → 240 + 24 = 264
        expect(headWidth(w, 'orders', 'source')).toBe(264)
        expect(headWidth(w, 'orders', 'source')).toBe(expectedAdaptiveWidth('策略ID', ['x'.repeat(30)]))
        // 未受影响的列同样只按表头 / 行内容定宽（不带类型基线）
        expect(headWidth(w, 'orders', 'price')).toBe(48 + 24)
        expect(headWidth(w, 'orders', 'time')).toBe(64 + 24)
        w.unmount()
      })

      it('委托：超 640 封顶 + 单元格 ds-table__cell-text 包裹 + 截断 td title 全文；未截断无 td title、行 title 不回归', async () => {
        const longSource = '长'.repeat(60) // 60 全角 = 780 > 616 → 封顶 640 并截断
        vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
          order({ order_id: 42, instrument_id: 'rb2601', strategy_id: longSource, status: 'NotTraded' }),
        ]))
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([]))
        const w = await mountDashboard()

        expect(headWidth(w, 'orders', 'source')).toBe(640)
        expect(w.get('[data-test="dashboard-orders-resize-source"]').attributes('aria-valuenow')).toBe('640')
        const row = w.get('[data-test="dashboard-order-row"]')
        for (const td of row.findAll('td')) {
          expect(td.find('.ds-table__cell-text').exists(), td.attributes('data-test')).toBe(true)
        }
        const sourceCell = cell(row, 'orders', 'source')
        expect(sourceCell.find('.ds-table__cell-text').text()).toBe(longSource)
        expect(sourceCell.attributes('title')).toBe(longSource)
        // 未截断的列不给 td title（否则会压掉行级 title）
        expect(cell(row, 'orders', 'orderContract').attributes('title')).toBeUndefined()
        expect(cell(row, 'orders', 'price').attributes('title')).toBeUndefined()
        expect(cell(row, 'orders', 'status').attributes('title')).toBeUndefined()
        // 操作列永不给 td title（按钮自带 title / 可访问名）
        expect(cell(row, 'orders', 'action').attributes('title')).toBeUndefined()
        // 既有行级 title（双击 / Enter 撤单）不回归
        expect(row.attributes('title')).toBe('双击或按 Enter 撤单')
        w.unmount()
      })

      it('资金：超 640 封顶 + 省略包裹 + 截断 td title；account 列 title 恒为 account_id（展示名再长也不换）', async () => {
        const longDesc = '正在连接交易服务器并等待结算单确认'.repeat(5) // 85 全角 = 1105 → 封顶 640
        const longName = '超长账户展示名称'.repeat(10) // 80 全角 = 1040 → 封顶 640
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse(
          [account({ account_id: 'acc_a' })], { online_accounts: ['acc_a'] }))
        seedTdAccountStatus('acc_a', { min: 0, max: 10, current: 5, desc: longDesc })
        // seedTdAccountStatus 覆写了注册表响应；重设为超长展示名（网关仍为 dztd_ctp，进程 Running）
        vi.mocked(tdApi.listAccounts).mockResolvedValue({
          available: true,
          accounts: [{ account_id: 'acc_a', account_name: longName, gateway: 'dztd_ctp', enabled: true }],
        })
        const w = await mountDashboard()
        const row = fundRow(w, 'acc_a')

        // 状态列：desc 85 全角 → 封顶 640；截断 → td title = 完整状态文案
        expect(headWidth(w, 'funds', 'status')).toBe(640)
        expect(w.get('[data-test="dashboard-funds-resize-status"]').attributes('aria-valuenow')).toBe('640')
        const statusCell = cell(row, 'funds', 'status')
        expect(statusCell.find('.ds-table__cell-text').exists()).toBe(true)
        expect(statusCell.attributes('title')).toBe(longDesc)

        // 固定核心首列「账户」：展示名 80 全角 → 封顶 640；title 仍是 account_id（ADR 0056 / #470 AC3）
        expect(headWidth(w, 'funds', 'fundAccount')).toBe(640)
        const accountCell = cell(row, 'funds', 'fundAccount')
        expect(accountCell.find('.ds-table__cell-text').text()).toBe(longName)
        expect(accountCell.attributes('title')).toBe('acc_a')

        for (const td of row.findAll('td')) {
          expect(td.find('.ds-table__cell-text').exists(), td.attributes('data-test')).toBe(true)
        }
        // 未截断列无 td title；has_data:true 行无行级 title
        expect(cell(row, 'funds', 'balance').attributes('title')).toBeUndefined()
        expect(cell(row, 'funds', 'flow').attributes('title')).toBeUndefined()
        expect(row.attributes('title')).toBeUndefined()
        w.unmount()
      })

      it('覆盖窄于文本时按截断给 title；状态列数组按行取最宽、title 用空格连接状态文案与警告文案', async () => {
        localStorage.setItem(TABLE_COLUMN_STATE_STORAGE_KEY, JSON.stringify({
          'dashboard:funds': {
            version: TABLE_COLUMN_STATE_VERSION,
            order: FUNDS_KEYS,
            visible: FUNDS_KEYS,
            widths: { status: 64 },
          },
        }))
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse(
          [account({ account_id: 'acc_a' })], { online_accounts: ['acc_a'] }))
        seedTdAccountStatus('acc_a', { min: 0, max: 10, current: 10 }, { settlementUnconfirmed: true })
        const w = await mountDashboard()
        const row = fundRow(w, 'acc_a')

        expect(headWidth(w, 'funds', 'status')).toBe(64)
        const statusCell = cell(row, 'funds', 'status')
        // 数组 ['已登录', '结算单未确认']：最宽行 6 全角 = 78 > 可用内容宽 40 → 截断
        expect(statusCell.attributes('title')).toBe('已登录 结算单未确认')
        expect(statusCell.find('[data-test="fund-settlement-unconfirmed"]').exists()).toBe(true)
        // 未覆盖列仍按自适应默认宽度（覆盖只作用于该列）：权益 12 字符 96 + 24
        expect(headWidth(w, 'funds', 'balance')).toBe(120)
        w.unmount()
      })

      it('拖拽 / 键盘覆盖 64–1200 并落盘（拖动中只改内存）；双击手柄只清该列覆盖回到自适应并立即持久化', async () => {
        const w = await mountWithRows()
        const priceStart = headWidth(w, 'orders', 'price')
        expect(priceStart).toBe(72)
        const priceResizer = w.get('[data-test="dashboard-orders-resize-price"]')

        // 先给「策略ID」一个键盘覆盖（对照：双击价格列不得清掉它）
        await w.get('[data-test="dashboard-orders-resize-source"]').trigger('keydown', { key: 'ArrowRight' })
        await nextTick()
        expect(headWidth(w, 'orders', 'source')).toBe(80 + COLUMN_WIDTH_STEP)
        expect(stateMap()['dashboard:orders']!.widths).toEqual({ source: 80 + COLUMN_WIDTH_STEP })

        // 真实鼠标拖拽：拖动中只改内存（存储未变），表头与数据单元格同步变宽
        const storedBeforeDrag = localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)
        priceResizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
        window.dispatchEvent(new MouseEvent('mousemove', { clientX: 160 }))
        await nextTick()
        expect(headWidth(w, 'orders', 'price')).toBe(priceStart + 60)
        expect(priceResizer.attributes('aria-valuenow')).toBe(String(priceStart + 60))
        const orderRow = w.get('[data-test="dashboard-order-row"]')
        expect((cell(orderRow, 'orders', 'price').element as HTMLElement).style.width)
          .toBe(`${priceStart + 60}px`)
        expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBe(storedBeforeDrag)
        window.dispatchEvent(new MouseEvent('mouseup'))
        await nextTick()
        expect(stateMap()['dashboard:orders']!.widths).toEqual({
          source: 80 + COLUMN_WIDTH_STEP,
          price: priceStart + 60,
        })

        // 覆盖范围 clamp 64–1200（拖到两端）
        priceResizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
        window.dispatchEvent(new MouseEvent('mousemove', { clientX: 10_000 }))
        await nextTick()
        expect(headWidth(w, 'orders', 'price')).toBe(COLUMN_WIDTH_OVERRIDE_MAX)
        expect(priceResizer.attributes('aria-valuenow')).toBe(String(COLUMN_WIDTH_OVERRIDE_MAX))
        window.dispatchEvent(new MouseEvent('mousemove', { clientX: -10_000 }))
        await nextTick()
        expect(headWidth(w, 'orders', 'price')).toBe(COLUMN_WIDTH_OVERRIDE_MIN)
        window.dispatchEvent(new MouseEvent('mouseup'))
        await nextTick()
        expect((stateMap()['dashboard:orders']!.widths as Record<string, number>).price)
          .toBe(COLUMN_WIDTH_OVERRIDE_MIN)
        // 键盘微调到 64 下界仍被夹紧（不越界）
        await priceResizer.trigger('keydown', { key: 'ArrowLeft' })
        await nextTick()
        expect(headWidth(w, 'orders', 'price')).toBe(COLUMN_WIDTH_OVERRIDE_MIN)

        // 双击手柄 → 只清 price 覆盖、回到自适应 72，source 覆盖保留，立即落盘
        await priceResizer.trigger('dblclick')
        await nextTick()
        expect(headWidth(w, 'orders', 'price')).toBe(priceStart)
        expect(headWidth(w, 'orders', 'source')).toBe(80 + COLUMN_WIDTH_STEP)
        expect(stateMap()['dashboard:orders']!.widths).toEqual({ source: 80 + COLUMN_WIDTH_STEP })
        // 双击已无覆盖的列是 no-op（不写坏状态）
        await priceResizer.trigger('dblclick')
        await nextTick()
        expect(stateMap()['dashboard:orders']!.widths).toEqual({ source: 80 + COLUMN_WIDTH_STEP })
        w.unmount()
      })

      it('覆盖不随新数据变化；委托表只按已加载行测宽（「仅挂单」过滤不抖动列宽）', async () => {
        vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
          order({ order_id: 42, instrument_id: 'rb2601', strategy_id: '/manual', status: 'NotTraded', sort_key: '002' }),
          order({
            order_id: 43, instrument_id: 'ag2602', strategy_id: 'x'.repeat(40),
            status: 'AllTraded', volume_traded: 10, sort_key: '001',
          }),
        ]))
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([]))
        const w = await mountDashboard()

        // source 列按已加载两行最宽（40 字符 = 320）→ 320 + 24 = 344
        expect(headWidth(w, 'orders', 'source')).toBe(344)
        // 仅挂单过滤只剩 1 行（短 source）：列宽不随可见行收缩（loadedRows 仍是全部已加载行）
        const pendingOnly = w.get('.dashboard-panel--orders .dashboard-panel__tools input[type="checkbox"]')
        await pendingOnly.setValue(true)
        expect(w.findAll('[data-test="dashboard-order-row"]')).toHaveLength(1)
        expect(headWidth(w, 'orders', 'source')).toBe(344)
        await pendingOnly.setValue(false)

        // 给 source 一个覆盖（键盘 ArrowRight → 360），随后新数据到达（source 更长、另一列也变长）
        await w.get('[data-test="dashboard-orders-resize-source"]').trigger('keydown', { key: 'ArrowRight' })
        await nextTick()
        expect(headWidth(w, 'orders', 'source')).toBe(360)

        vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
          order({ order_id: 44, instrument_id: 'y'.repeat(30), strategy_id: 'x'.repeat(50), status: 'AllTraded', sort_key: '003' }),
        ]))
        await useTdOrdersStore().resetAndReload()
        await flushPromises()
        await nextTick()
        // 覆盖列 source 保持 360（自适应已涨到 50 字符 400 + 24 = 424）；
        // 未覆盖的固定核心列「合约」跟随新数据涨到 30 字符 240 + 图标占位 29 + 24 = 293
        expect(headWidth(w, 'orders', 'source')).toBe(360)
        expect(headWidth(w, 'orders', 'orderContract')).toBe(293)
        expect(headWidth(w, 'orders', 'price')).toBe(72)
        expect(stateMap()['dashboard:orders']!.widths).toEqual({ source: 360 })
        w.unmount()
      })

      it('合约列测量计入状态图标占位（图标 12px 盒 + 空格）；图标在单元格内、title 只给合约全文', async () => {
        vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
          order({ order_id: 42, instrument_id: 'C'.repeat(70), status: 'NotTraded' }),
        ]))
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([]))
        const w = await mountDashboard()

        // 70 ASCII × 8 = 560 + 图标保守占位 29 + 内边距 24 = 613（未封顶；不含图标会是 584）
        expect(headWidth(w, 'orders', 'orderContract')).toBe(613)
        const row = w.get('[data-test="dashboard-order-row"]')
        const contractCell = cell(row, 'orders', 'orderContract')
        expect(contractCell.find('.order-status-icon').text()).toBe('◷')
        // 默认宽度 = 内容 + 内边距 → 文本恰好放下，不截断 → 无 td title（行级 title 仍生效）
        expect(contractCell.attributes('title')).toBeUndefined()
        expect(row.attributes('title')).toBe('双击或按 Enter 撤单')
        w.unmount()
      })

      it('固定核心合约列窄覆盖：实际已省略时 title 给合约全文（核心列不可移出首列，#1232）', async () => {
        // 预置：可调列 source 排首位；固定核心合约列覆盖 64px（窄于图标 + 合约文本）
        const movedOrder = ['source', 'account', 'direction', 'filled', 'price', 'avgPrice', 'time', 'status', 'action']
        localStorage.setItem(TABLE_COLUMN_STATE_STORAGE_KEY, JSON.stringify({
          'dashboard:orders': {
            version: TABLE_COLUMN_STATE_VERSION,
            order: movedOrder,
            visible: movedOrder,
            widths: { orderContract: COLUMN_WIDTH_OVERRIDE_MIN },
          },
        }))
        vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
          order({ order_id: 42, instrument_id: 'rb2601', strategy_id: '/manual', status: 'NotTraded' }),
        ]))
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([]))
        const w = await mountDashboard()

        expect(headKeys(w, 'orders')).toEqual(movedOrder)
        expect(allHeadKeys(w, 'orders')).toEqual(['orderContract', ...movedOrder])
        const row = w.get('[data-test="dashboard-order-row"]')
        const contractCell = cell(row, 'orders', 'orderContract')
        expect((contractCell.element as HTMLElement).style.width).toBe(`${COLUMN_WIDTH_OVERRIDE_MIN}px`)
        // 实际内容：图标 12px + 空格 + 'rb2601' 48px = ~64px > 64 - 24 = 40px → 省略；title 给合约全文
        expect(contractCell.find('.order-status-icon').exists()).toBe(true)
        expect(contractCell.attributes('title')).toBe('rb2601')
        // 相邻 source 列未截断 → 无 td title
        expect(cell(row, 'orders', 'source').attributes('title')).toBeUndefined()
        w.unmount()
      })

      it('超长合约封顶 640 + title 全文；表头 / 单元格内层 max-width = 列宽 - 24（真实 auto 布局才截断）', async () => {
        const longContract = 'C'.repeat(100) // 29 + 800 + 24 → 封顶 640
        vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
          order({ order_id: 42, instrument_id: longContract, status: 'AllTraded' }),
        ]))
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
          account({ account_id: 'acc_a' }),
        ]))
        const w = await mountDashboard()

        expect(headWidth(w, 'orders', 'orderContract')).toBe(640)
        const contractCell = cell(w.get('[data-test="dashboard-order-row"]'), 'orders', 'orderContract')
        expect(contractCell.attributes('title')).toBe(longContract)

        // 内层文本容器由 TableTextCell 给出 max-width = 列宽 - 24（表头与数据单元格同源）
        for (const key of ORDER_HEAD_KEYS_ADMIN) {
          const width = headWidth(w, 'orders', key)
          const headWrap = w.get(`[data-test="dashboard-orders-head-${key}"] .ds-table__cell-text`)
          expect((headWrap.element as HTMLElement).style.maxWidth, `orders/${key}`).toBe(`${width - 24}px`)
          const cellWrap = cell(w.get('[data-test="dashboard-order-row"]'), 'orders', key).find('.ds-table__cell-text')
          expect((cellWrap.element as HTMLElement).style.maxWidth, `orders/${key} cell`).toBe(`${width - 24}px`)
        }
        expect((w.get('[data-test="dashboard-orders-head-orderContract"] .ds-table__cell-text').element as HTMLElement).style.maxWidth)
          .toBe('616px')
        // 表头 title 恒给列标签全文（覆盖窄于表头 / 表头省略时悬停可见）
        expect(w.get('[data-test="dashboard-orders-head-orderContract"]').attributes('title')).toBe('合约')

        // 资金表同样：表头与单元格内层 max-width = 列宽 - 24
        for (const key of FUND_HEAD_KEYS) {
          const width = headWidth(w, 'funds', key)
          const headWrap = w.get(`[data-test="dashboard-funds-head-${key}"] .ds-table__cell-text`)
          expect((headWrap.element as HTMLElement).style.maxWidth, `funds/${key}`).toBe(`${width - 24}px`)
          const cellWrap = cell(fundRow(w, 'acc_a'), 'funds', key).find('.ds-table__cell-text')
          expect((cellWrap.element as HTMLElement).style.maxWidth, `funds/${key} cell`).toBe(`${width - 24}px`)
        }
        w.unmount()
      })

      it('两表列宽互不串台：委托覆盖不影响资金自适应与持久化条目；各自双击重置只清自己的覆盖', async () => {
        const w = await mountWithRows()
        expect(headWidth(w, 'funds', 'balance')).toBe(120)
        await w.get('[data-test="dashboard-orders-resize-price"]').trigger('keydown', { key: 'ArrowRight' })
        await nextTick()
        expect(headWidth(w, 'orders', 'price')).toBe(72 + COLUMN_WIDTH_STEP)
        expect(headWidth(w, 'funds', 'balance')).toBe(120)
        expect(stateMap()['dashboard:funds']).toBeUndefined()
        expect(stateMap()['dashboard:orders']!.widths).toEqual({ price: 72 + COLUMN_WIDTH_STEP })

        await w.get('[data-test="dashboard-funds-resize-balance"]').trigger('keydown', { key: 'ArrowRight' })
        await nextTick()
        expect(stateMap()['dashboard:funds']!.widths).toEqual({ balance: 120 + COLUMN_WIDTH_STEP })
        await w.get('[data-test="dashboard-funds-resize-balance"]').trigger('dblclick')
        await nextTick()
        expect(headWidth(w, 'funds', 'balance')).toBe(120)
        expect(stateMap()['dashboard:funds']!.widths).toEqual({})
        // 资金表的双击重置不碰委托表覆盖
        expect(headWidth(w, 'orders', 'price')).toBe(72 + COLUMN_WIDTH_STEP)
        expect(stateMap()['dashboard:orders']!.widths).toEqual({ price: 72 + COLUMN_WIDTH_STEP })
        w.unmount()
      })
    })

    // ===== #1232：委托 / 资金表固定核心首列与显示统一（父 spec #1228）=====
    describe('#1232 委托 / 资金表固定核心首列与显示统一', () => {
      function seedDashboardStates(states: Record<string, unknown>): void {
        localStorage.setItem(TABLE_COLUMN_STATE_STORAGE_KEY, JSON.stringify(states))
      }

      it('委托「合约」为固定核心首列：不进对话框、不可隐藏 / 调整列顺序、始终冻结，表头 / 字体与持仓合约代码列一致，状态图标留在格内', async () => {
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([position()]))
        const w = await mountWithRows()
        const row = w.get('[data-test="dashboard-order-row"]')
        const coreHead = w.get('[data-test="dashboard-orders-head-orderContract"]')
        const coreCell = cell(row, 'orders', 'orderContract')

        // 核心首列 = 首列 th / 首列 td，始终 frozen（单列冻结：不带 frozen-last、不绑动态偏移变量）
        expect(w.get('.dashboard-panel--orders thead tr').findAll('th')[0]!.attributes('data-test'))
          .toBe('dashboard-orders-head-orderContract')
        expect(row.findAll('td')[0]!.attributes('data-test')).toBe('dashboard-orders-cell-orderContract')
        expect(coreHead.classes()).toEqual(expect.arrayContaining(['dashboard-panel__th', 'frozen']))
        expect(coreHead.classes()).not.toContain('frozen-last')
        expect(coreCell.classes()).toContain('frozen')
        expect(coreCell.classes()).not.toContain('frozen-last')
        expect((coreHead.element as HTMLElement).style.getPropertyValue('--frozen-column-offset')).toBe('')
        expect((coreCell.element as HTMLElement).style.getPropertyValue('--frozen-column-offset')).toBe('')
        expect(coreHead.text()).toBe('合约')
        expect(coreHead.attributes('title')).toBe('合约')

        // 字体与持仓「合约代码」固定核心首列一致（同一组类：frozen + cell-text + dashboard-panel__cell-strong）
        const positionCell = w.get('[data-test="position-row-instrument"]')
        expect(coreCell.classes()).toEqual(positionCell.classes())
        expect(coreCell.classes()).toEqual(expect.arrayContaining(['cell-text', 'dashboard-panel__cell-strong']))

        // 状态图标（既有 ✓ / ✗ / ◷ 映射）仍在合约单元格内
        expect(coreCell.find('.order-status-icon').exists()).toBe(true)
        expect(coreCell.find('.order-status-icon').text()).toBe('◷')
        expect(coreCell.text()).toContain('rb2601')

        // 不进列设置对话框：不可隐藏 / 调整列顺序（新 key 与旧 key 都不出现）
        await openSettings(w, 'orders')
        expect(dialogColumnKeys()).toEqual(ORDERS_KEYS_ADMIN)
        expect(dialogColumnLabels()).toEqual(ORDERS_LABELS_ADMIN)
        expect(dialogColumnLabels()).not.toContain('合约')
        for (const key of ['orderContract', 'contract']) {
          expect(dialogColumnKeys()).not.toContain(key)
          expect(bodyDom().find(`[data-test="td-column-row-${key}"]`).exists()).toBe(false)
          expect(bodyDom().find(`[data-test="td-column-visible-${key}"]`).exists()).toBe(false)
          expect(bodyDom().find(`[data-test="td-column-up-${key}"]`).exists()).toBe(false)
          expect(bodyDom().find(`[data-test="td-column-down-${key}"]`).exists()).toBe(false)
        }
        await closeSettings()
        w.unmount()
      })

      it('委托「账户」可调列显示账户名称（空回落 ID）并悬停 title 账户 ID；均价去 cell-inherit；语义色 / 弱化保留', async () => {
        vi.mocked(tdApi.listAccounts).mockResolvedValue({
          available: true,
          accounts: [
            { account_id: 'acc_a', account_name: '主账户', gateway: 'dztd_ctp', enabled: true },
            { account_id: 'acc_b', account_name: '', gateway: 'dztd_ctp', enabled: true },
          ],
        })
        vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
          order({
            order_id: 51, account_id: 'acc_a', sort_key: '004', status: 'AllTraded', volume_traded: 10,
            avg_price: 3501.5, direction: 'Long',
          }),
          order({ order_id: 52, account_id: 'acc_b', sort_key: '003', status: 'NotTraded', direction: 'Short' }),
          order({ order_id: 53, account_id: '', sort_key: '002', status: 'Cancelled', direction: 'Net' }),
          order({ order_id: 54, account_id: 'acc_a', sort_key: '001', status: 'Rejected', direction: 'Unknown' }),
        ], { online_accounts: ['acc_a', 'acc_b'] }))
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([account()]))
        const w = await mountDashboard()
        const rows = w.findAll('[data-test="dashboard-order-row"]')
        expect(rows).toHaveLength(4)
        // sort_key 降序 → 51 (acc_a/主账户) / 52 (acc_b/无名字) / 53 (无 account_id) / 54 (acc_a)
        const [r51, r52, r53, r54] = rows

        // 账户名称展示：有展示名显示名称、空名回落 account_id；无 account_id 保留占位「—」；
        // 有值时悬停 title 恒为账户 ID，不给 title 时不得压掉行级 title
        expect(cell(r51!, 'orders', 'account').text()).toBe('主账户')
        expect(cell(r51!, 'orders', 'account').attributes('title')).toBe('acc_a')
        expect(cell(r52!, 'orders', 'account').text()).toBe('acc_b')
        expect(cell(r52!, 'orders', 'account').attributes('title')).toBe('acc_b')
        expect(r52!.attributes('title')).toBe('双击或按 Enter 撤单')
        expect(cell(r53!, 'orders', 'account').text()).toBe('—')
        expect(cell(r53!, 'orders', 'account').attributes('title')).toBeUndefined()
        expect(cell(r54!, 'orders', 'account').text()).toBe('主账户')
        expect(cell(r54!, 'orders', 'account').attributes('title')).toBe('acc_a')

        // 「账户」仍是可调列：在列设置里、可显隐
        await openSettings(w, 'orders')
        expect(dialogColumnKeys()).toContain('account')
        expect(dialogColumnLabels()).toContain('账户')
        expect((bodyDom().get('[data-test="td-column-visible-account"]').element as HTMLInputElement).checked).toBe(true)
        await closeSettings()

        // 「均价」去掉 cell-inherit 深色例外：有值 / 占位都不带；占位仍弱化
        const priced = cell(r51!, 'orders', 'avgPrice')
        expect(priced.text()).toBe('3501.5')
        expect(priced.classes()).toContain('cell-num')
        expect(priced.classes()).not.toContain('cell-inherit')
        expect(priced.classes()).not.toContain('cell-muted')
        const placeholder = cell(r52!, 'orders', 'avgPrice')
        expect(placeholder.text()).toBe('—')
        expect(placeholder.classes()).toContain('cell-muted')
        expect(placeholder.classes()).not.toContain('cell-inherit')

        // 其余数据格普通字体（无 dashboard-panel__cell-strong）+ 语义类保留
        for (const key of ['source', 'account', 'direction', 'filled', 'price', 'avgPrice', 'time', 'status']) {
          for (const row of rows) {
            expect(cell(row, 'orders', key).classes(), `orders/${key}`).not.toContain('cell-inherit')
            expect(cell(row, 'orders', key).classes(), `orders/${key}`).not.toContain('dashboard-panel__cell-strong')
          }
        }
        expect(cell(r51!, 'orders', 'direction').classes()).toContain('trade-buy')
        expect(cell(r52!, 'orders', 'direction').classes()).toContain('trade-sell')
        expect(cell(r53!, 'orders', 'direction').classes()).toContain('cell-muted')
        expect(cell(r53!, 'orders', 'direction').classes()).not.toContain('trade-buy')
        expect(cell(r54!, 'orders', 'direction').classes()).toContain('cell-muted')
        expect(cell(r51!, 'orders', 'source').classes()).toContain('cell-text--secondary')
        expect(cell(r51!, 'orders', 'account').classes()).toContain('cell-text--secondary')
        expect(cell(r51!, 'orders', 'status').find('.ds-tag').exists()).toBe(true)
        expect(r53!.classes()).toContain('order-row--cancelled')
        expect(r54!.classes()).toContain('order-row--rejected')
        w.unmount()
      })

      it('资金「账户」为固定核心首列：不进对话框、始终冻结，账户名称 + title ID、字体一致；其余 8 列可调且无动态冻结', async () => {
        vi.mocked(tdApi.listAccounts).mockResolvedValue({
          available: true,
          accounts: [
            { account_id: 'acc_a', account_name: '主账户', gateway: 'dztd_ctp', enabled: true },
            { account_id: 'acc_b', account_name: '', gateway: 'dztd_ctp', enabled: true },
          ],
        })
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
          account({ account_id: 'acc_a' }),
          account({ account_id: 'acc_b', seq: 11 }),
        ], { online_accounts: ['acc_a', 'acc_b'] }))
        const w = await mountDashboard()
        const rowA = fundRow(w, 'acc_a')
        const rowB = fundRow(w, 'acc_b')
        const coreHead = w.get('[data-test="dashboard-funds-head-fundAccount"]')
        const coreCellA = cell(rowA, 'funds', 'fundAccount')

        // 首列 th / td，始终 frozen（单列冻结，不带 frozen-last / 动态偏移）
        expect(w.get('.dashboard-panel--fund thead tr').findAll('th')[0]!.attributes('data-test'))
          .toBe('dashboard-funds-head-fundAccount')
        expect(rowA.findAll('td')[0]!.attributes('data-test')).toBe('dashboard-funds-cell-fundAccount')
        expect(coreHead.text()).toBe('账户')
        expect(coreHead.attributes('title')).toBe('账户')
        expect(coreHead.classes()).toEqual(expect.arrayContaining(['dashboard-panel__th', 'frozen']))
        expect(coreHead.classes()).not.toContain('frozen-last')
        expect(coreCellA.classes()).toEqual(expect.arrayContaining(['frozen', 'cell-text', 'dashboard-panel__cell-strong']))
        expect(coreCellA.classes()).not.toContain('frozen-last')
        expect((coreHead.element as HTMLElement).style.getPropertyValue('--frozen-column-offset')).toBe('')
        expect((coreCellA.element as HTMLElement).style.getPropertyValue('--frozen-column-offset')).toBe('')

        // 值显示账户名称（空回落账户 ID），title 恒为账户 ID
        expect(coreCellA.text()).toBe('主账户')
        expect(coreCellA.attributes('title')).toBe('acc_a')
        expect(cell(rowB, 'funds', 'fundAccount').text()).toBe('acc_b')
        expect(cell(rowB, 'funds', 'fundAccount').attributes('title')).toBe('acc_b')

        // 其余 8 列可调：对话框 / 标签不含固定核心列；新 / 旧 key 都不出现
        await openSettings(w, 'funds')
        expect(dialogColumnKeys()).toEqual(FUNDS_KEYS)
        expect(dialogColumnLabels()).toEqual(FUNDS_LABELS)
        expect(dialogColumnLabels()).not.toContain('账户')
        for (const key of ['fundAccount', 'account']) {
          expect(dialogColumnKeys()).not.toContain(key)
          expect(bodyDom().find(`[data-test="td-column-row-${key}"]`).exists()).toBe(false)
          expect(bodyDom().find(`[data-test="td-column-visible-${key}"]`).exists()).toBe(false)
          expect(bodyDom().find(`[data-test="td-column-up-${key}"]`).exists()).toBe(false)
          expect(bodyDom().find(`[data-test="td-column-down-${key}"]`).exists()).toBe(false)
        }
        // 上移「权益」到可调列首位：核心账户列仍在最前且冻结；可调列不再动态冻结
        await bodyDom().get('[data-test="td-column-up-balance"]').trigger('click')
        await nextTick()
        expect(allHeadKeys(w, 'funds')).toEqual([
          'fundAccount', 'balance', 'status', 'available', 'frozen', 'margin', 'commission', 'withdraw', 'flow',
        ])
        expect(allRowCellKeys(rowA, 'funds')).toEqual([
          'fundAccount', 'balance', 'status', 'available', 'frozen', 'margin', 'commission', 'withdraw', 'flow',
        ])
        expect(w.get('[data-test="dashboard-funds-head-balance"]').classes()).not.toContain('frozen')
        expect(cell(rowA, 'funds', 'balance').classes()).not.toContain('frozen')
        expect(w.get('[data-test="dashboard-funds-head-fundAccount"]').classes())
          .toEqual(expect.arrayContaining(['frozen', 'dashboard-panel__th']))
        expect(cell(rowA, 'funds', 'fundAccount').classes()).toContain('frozen')
        await closeSettings()
        w.unmount()
      })

      it('固定核心首列接入列宽引擎：自适应 / 截断 title / 拖拽与键盘覆盖 / 本地按用户持久化 / 重置列宽，且不上行 widths', async () => {
        loginAs(7)
        const longContract = 'IF2601'.repeat(17) // 102 ASCII = 816
        const longName = '超长账户展示名称'.repeat(10) // 80 全角 = 1040
        vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
          order({ order_id: 51, instrument_id: longContract, status: 'AllTraded', volume_traded: 10, sort_key: '002' }),
          order({ order_id: 52, instrument_id: 'rb2601', status: 'NotTraded', sort_key: '001' }),
        ]))
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse(
          [account({ account_id: 'acc_a' })], { online_accounts: ['acc_a'] }))
        seedTdAccountStatus('acc_a', { min: 0, max: 10, current: 10 })
        vi.mocked(tdApi.listAccounts).mockResolvedValue({
          available: true,
          accounts: [{ account_id: 'acc_a', account_name: longName, gateway: 'dztd_ctp', enabled: true }],
        })
        // 登录用户 7 → 本地页条键带 `:7` 后缀（两表预置 order / visible 基线：列宽写入只见
        // widths 变化，不触发首笔默认 order/visible 上行）
        localStorage.setItem(`${TABLE_COLUMN_STATE_STORAGE_KEY}:7`, JSON.stringify({
          'dashboard:orders': {
            version: TABLE_COLUMN_STATE_VERSION,
            order: ORDERS_KEYS_ADMIN,
            visible: ORDERS_KEYS_ADMIN,
            widths: { orderContract: 5000 },
          },
          'dashboard:funds': {
            version: TABLE_COLUMN_STATE_VERSION,
            order: FUNDS_KEYS,
            visible: FUNDS_KEYS,
            widths: {},
          },
        }))
        const w = await mountDashboard()
        await flushPromises()
        await nextTick()
        const orderRows = w.findAll('[data-test="dashboard-order-row"]')
        expect(orderRows).toHaveLength(2)
        const longRow = orderRows[0]!
        const shortRow = orderRows[1]!
        const orderHead = w.get('[data-test="dashboard-orders-head-orderContract"]')
        const longCell = cell(longRow, 'orders', 'orderContract')

        // 预置超上限覆盖 5000 → normalize 夹到 1200；th / td / aria-valuenow 同源
        expect(COLUMN_WIDTH_OVERRIDE_MAX).toBe(1200)
        expect(pxOf(orderHead)).toBe(1200)
        expect(pxOf(longCell)).toBe(1200)
        expect(w.get('[data-test="dashboard-orders-resize-orderContract"]').attributes('aria-valuenow')).toBe('1200')
        // 1200 宽下长合约不截断 → 无 td title；未截断短合约也不给 title（行级 title 保留）
        expect(longCell.attributes('title')).toBeUndefined()
        expect(cell(shortRow, 'orders', 'orderContract').attributes('title')).toBeUndefined()
        expect(shortRow.attributes('title')).toBe('双击或按 Enter 撤单')
        expect(userPreferencesApi.put).not.toHaveBeenCalled()

        // 资金固定核心首列自适应：长展示名 → 封顶 640；title 恒为账户 ID（即使展示名截断）
        const fundRowEl = fundRow(w, 'acc_a')
        const fundHead = w.get('[data-test="dashboard-funds-head-fundAccount"]')
        const fundCell = cell(fundRowEl, 'funds', 'fundAccount')
        expect(headWidth(w, 'funds', 'fundAccount')).toBe(640)
        expect(pxOf(fundCell)).toBe(640)
        expect((fundHead.get('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe('616px')
        expect((fundCell.get('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe('616px')
        expect(fundCell.get('.ds-table__cell-text').text()).toBe(longName)
        expect(fundCell.attributes('title')).toBe('acc_a')
        expect(w.get('[data-test="dashboard-funds-resize-fundAccount"]').attributes('aria-valuenow')).toBe('640')

        // 双击核心列手柄：清覆盖回自适应（长合约 816 + 图标占位 29 + 24 → 封顶 640），截断给全文 title
        await w.get('[data-test="dashboard-orders-resize-orderContract"]').trigger('dblclick')
        await flushPromises()
        expect(headWidth(w, 'orders', 'orderContract')).toBe(640)
        expect(pxOf(cell(longRow, 'orders', 'orderContract'))).toBe(640)
        expect(cell(longRow, 'orders', 'orderContract').attributes('title')).toBe(longContract)
        expect(cell(shortRow, 'orders', 'orderContract').attributes('title')).toBeUndefined()
        expect(shortRow.attributes('title')).toBe('双击或按 Enter 撤单')
        expect(stateMap(':7')['dashboard:orders']!.widths).toEqual({})
        expect(userPreferencesApi.put).not.toHaveBeenCalled()

        // 键盘覆盖：ArrowRight +16 落盘到用户页条 widths；不上行
        await w.get('[data-test="dashboard-orders-resize-orderContract"]').trigger('keydown', { key: 'ArrowRight' })
        await flushPromises()
        const widened = 640 + COLUMN_WIDTH_STEP
        expect(headWidth(w, 'orders', 'orderContract')).toBe(widened)
        expect(pxOf(cell(longRow, 'orders', 'orderContract'))).toBe(widened)
        expect(w.get('[data-test="dashboard-orders-resize-orderContract"]').attributes('aria-valuenow')).toBe(String(widened))
        expect(stateMap(':7')['dashboard:orders']!.widths).toEqual({ orderContract: widened })
        expect(userPreferencesApi.put).not.toHaveBeenCalled()

        // 拖拽核心列到下限 64（clamp 64–1200），落盘
        const orderResizer = w.get('[data-test="dashboard-orders-resize-orderContract"]')
        orderResizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
        window.dispatchEvent(new MouseEvent('mousemove', { clientX: -10_000 }))
        await nextTick()
        expect(headWidth(w, 'orders', 'orderContract')).toBe(COLUMN_WIDTH_OVERRIDE_MIN)
        window.dispatchEvent(new MouseEvent('mouseup'))
        await nextTick()
        expect(stateMap(':7')['dashboard:orders']!.widths).toEqual({ orderContract: COLUMN_WIDTH_OVERRIDE_MIN })
        expect(userPreferencesApi.put).not.toHaveBeenCalled()

        // 「重置列宽」可用并覆盖固定核心列：回自适应、widths 清空、order/visible 保留且不含核心 key
        await openSettings(w, 'orders')
        expect(bodyDom().get('[data-test="td-column-reset-widths"]').attributes('disabled')).toBeUndefined()
        await bodyDom().get('[data-test="td-column-reset-widths"]').trigger('click')
        await flushPromises()
        expect(headWidth(w, 'orders', 'orderContract')).toBe(640)
        expect(stateMap(':7')['dashboard:orders']!.widths).toEqual({})
        const persistedOrders = stateMap(':7')['dashboard:orders']!
        expect(persistedOrders.order).toEqual(ORDERS_KEYS_ADMIN)
        expect(persistedOrders.visible).toEqual(ORDERS_KEYS_ADMIN)
        expect(persistedOrders.order).not.toContain('orderContract')
        expect(persistedOrders.visible).not.toContain('orderContract')
        expect(userPreferencesApi.put).not.toHaveBeenCalled()
        await closeSettings()

        // 资金核心列：键盘 ArrowLeft -16；拖拽到上限 1200；双击回自适应
        await w.get('[data-test="dashboard-funds-resize-fundAccount"]').trigger('keydown', { key: 'ArrowLeft' })
        await flushPromises()
        expect(headWidth(w, 'funds', 'fundAccount')).toBe(640 - COLUMN_WIDTH_STEP)
        expect(stateMap(':7')['dashboard:funds']!.widths).toEqual({ fundAccount: 640 - COLUMN_WIDTH_STEP })
        expect(userPreferencesApi.put).not.toHaveBeenCalled()
        const fundResizer = w.get('[data-test="dashboard-funds-resize-fundAccount"]')
        fundResizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
        window.dispatchEvent(new MouseEvent('mousemove', { clientX: 10_000 }))
        await nextTick()
        expect(headWidth(w, 'funds', 'fundAccount')).toBe(COLUMN_WIDTH_OVERRIDE_MAX)
        window.dispatchEvent(new MouseEvent('mouseup'))
        await nextTick()
        expect((stateMap(':7')['dashboard:funds']!.widths as Record<string, number>).fundAccount)
          .toBe(COLUMN_WIDTH_OVERRIDE_MAX)
        await w.get('[data-test="dashboard-funds-resize-fundAccount"]').trigger('dblclick')
        await flushPromises()
        expect(headWidth(w, 'funds', 'fundAccount')).toBe(640)
        expect(stateMap(':7')['dashboard:funds']!.widths).toEqual({})

        // 核心列宽只留本地：随后一次显隐修改只上行 order / visible（不含 widths / 核心 key）
        await w.get('[data-test="dashboard-funds-resize-fundAccount"]').trigger('keydown', { key: 'ArrowRight' })
        await flushPromises()
        expect(stateMap(':7')['dashboard:funds']!.widths).toEqual({ fundAccount: 640 + COLUMN_WIDTH_STEP })
        await openSettings(w, 'funds')
        await bodyDom().get('[data-test="td-column-visible-flow"]').trigger('change')
        await flushPromises()
        expect(userPreferencesApi.put).toHaveBeenCalledTimes(1)
        const [putKey, patch] = vi.mocked(userPreferencesApi.put).mock.calls[0] as [string, Record<string, unknown>]
        expect(putKey).toBe('table-column-state')
        expect(patch).toEqual({
          'dashboard:funds': {
            order: FUNDS_KEYS,
            visible: FUNDS_KEYS.filter(key => key !== 'flow'),
          },
        })
        expect(JSON.stringify(patch)).not.toContain('widths')
        expect(JSON.stringify(patch)).not.toContain('fundAccount')
        expect(stateMap(':7')['dashboard:funds']!.widths).toEqual({ fundAccount: 640 + COLUMN_WIDTH_STEP })
        await closeSettings()
        w.unmount()
      })

      it('旧列状态兼容：旧 contract / account 键在 order / visible / widths 按未知列丢弃，其余偏好保留，更新后落盘不含旧键', async () => {
        seedDashboardStates({
          'dashboard:orders': {
            version: TABLE_COLUMN_STATE_VERSION,
            order: ['contract', 'price', 'source', 'account', 'direction', 'filled', 'avgPrice', 'time', 'status', 'action'],
            visible: ['contract', 'price', 'source', 'account', 'direction', 'filled', 'avgPrice', 'status', 'action'],
            widths: { contract: 500, price: 142, ghost: 999 },
          },
          'dashboard:funds': {
            version: TABLE_COLUMN_STATE_VERSION,
            order: ['account', 'status', 'balance', 'available', 'frozen', 'margin', 'commission', 'withdraw', 'flow'],
            visible: ['account', 'status', 'balance', 'margin', 'commission', 'withdraw', 'flow'],
            widths: { account: 500, balance: 200, ghost: 888 },
          },
        })
        const w = await mountWithRows()
        await flushPromises()

        // 委托：旧 contract 在 order / visible / widths 丢弃；其余可调列顺序 / 显隐 / 列宽保留
        expect(headKeys(w, 'orders')).toEqual([
          'price', 'source', 'account', 'direction', 'filled', 'avgPrice', 'status', 'action',
        ])
        expect(allHeadKeys(w, 'orders')).toEqual([
          'orderContract', 'price', 'source', 'account', 'direction', 'filled', 'avgPrice', 'status', 'action',
        ])
        expect(w.find('[data-test="dashboard-orders-head-time"]').exists()).toBe(false)
        expect(w.find('[data-test="dashboard-orders-head-contract"]').exists()).toBe(false)
        expect(pxOf(w.get('[data-test="dashboard-orders-head-orderContract"]')))
          .toBe(expectedAdaptiveWidth('合约', ['◷  rb2601', '✓  ag2602']))
        expect(pxOf(w.get('[data-test="dashboard-orders-head-price"]'))).toBe(142)

        // 资金：旧 account 在 order / visible / widths 丢弃；其余可调列顺序 / 显隐 / 列宽保留
        expect(headKeys(w, 'funds')).toEqual(['status', 'balance', 'margin', 'commission', 'withdraw', 'flow'])
        expect(allHeadKeys(w, 'funds')).toEqual([
          'fundAccount', 'status', 'balance', 'margin', 'commission', 'withdraw', 'flow',
        ])
        expect(w.find('[data-test="dashboard-funds-head-account"]').exists()).toBe(false)
        expect(headWidth(w, 'funds', 'fundAccount'))
          .toBe(expectedAdaptiveWidth('账户', ['acc_a', 'acc_b'], 0, SORT_HEADER_EXTRA_WIDTH))
        expect(pxOf(w.get('[data-test="dashboard-funds-head-balance"]'))).toBe(200)

        // 列设置对话框仍列出全部可调列（旧偏好顺序保留），不含旧 / 新核心 key
        await openSettings(w, 'orders')
        expect(dialogColumnKeys()).toEqual([
          'price', 'source', 'account', 'direction', 'filled', 'avgPrice', 'time', 'status', 'action',
        ])
        expect(dialogColumnLabels()).not.toContain('合约')
        await closeSettings()
        await openSettings(w, 'funds')
        expect(dialogColumnKeys()).toEqual(FUNDS_KEYS)
        expect(dialogColumnLabels()).not.toContain('账户')
        await closeSettings()

        // 触发一次写盘（键盘微调两表各一列）：规范化后的状态落盘，旧键彻底消失
        await w.get('[data-test="dashboard-orders-resize-price"]').trigger('keydown', { key: 'ArrowRight' })
        await nextTick()
        await w.get('[data-test="dashboard-funds-resize-balance"]').trigger('keydown', { key: 'ArrowRight' })
        await nextTick()
        const map = stateMap()
        const ordersEntry = map['dashboard:orders']!
        expect(ordersEntry.order).toEqual([
          'price', 'source', 'account', 'direction', 'filled', 'avgPrice', 'time', 'status', 'action',
        ])
        expect(ordersEntry.visible).toEqual([
          'price', 'source', 'account', 'direction', 'filled', 'avgPrice', 'status', 'action',
        ])
        expect(ordersEntry.widths).toEqual({ price: 142 + COLUMN_WIDTH_STEP })
        expect(JSON.stringify(ordersEntry)).not.toContain('contract')
        expect(JSON.stringify(ordersEntry)).not.toContain('ghost')
        const fundsEntry = map['dashboard:funds']!
        expect(fundsEntry.order).toEqual(FUNDS_KEYS)
        expect(fundsEntry.visible).toEqual(['status', 'balance', 'margin', 'commission', 'withdraw', 'flow'])
        expect(fundsEntry.widths).toEqual({ balance: 200 + COLUMN_WIDTH_STEP })
        expect(JSON.stringify(fundsEntry)).not.toContain('account')
        expect(JSON.stringify(fundsEntry)).not.toContain('ghost')
        expect(userPreferencesApi.put).not.toHaveBeenCalled()
        w.unmount()
      })

      it('空态 colspan = 固定核心列 + 可见可调列（核心列不参与隐藏）；全部可调列隐藏时仅核心列渲染、保底 1、无多列 sticky', async () => {
        seedDashboardStates({
          'dashboard:orders': {
            version: TABLE_COLUMN_STATE_VERSION, order: ORDERS_KEYS_ADMIN, visible: [], widths: {},
          },
          'dashboard:funds': {
            version: TABLE_COLUMN_STATE_VERSION, order: FUNDS_KEYS, visible: [], widths: {},
          },
        })
        const w = await mountDashboard()
        // 空行：colspan = 1 核心列 + 0 可调列 = 1（保底 1，核心列不可隐藏）
        expect(w.get('[data-test="orders-empty"]').attributes('colspan')).toBe('1')
        expect(w.get('[data-test="fund-empty"]').attributes('colspan')).toBe('1')
        expect(allHeadKeys(w, 'orders')).toEqual(['orderContract'])
        expect(allHeadKeys(w, 'funds')).toEqual(['fundAccount'])
        expect(w.find('[data-test="dashboard-orders-head-source"]').exists()).toBe(false)
        expect(w.find('[data-test="dashboard-funds-head-status"]').exists()).toBe(false)
        for (const selector of ['.dashboard-panel--orders', '.dashboard-panel--fund']) {
          const panelEl = w.get(selector)
          expect(panelEl.findAll('thead th.frozen')).toHaveLength(1)
          expect(panelEl.findAll('.frozen-last')).toHaveLength(0)
        }
        w.unmount()

        // 有行 + 全部可调列隐藏：数据行只剩核心首列，仍冻结
        const w2 = await mountWithRows()
        const orderRow = w2.get('[data-test="dashboard-order-row"]')
        expect(allRowCellKeys(orderRow, 'orders')).toEqual(['orderContract'])
        expect(orderRow.findAll('td')).toHaveLength(1)
        expect(cell(orderRow, 'orders', 'orderContract').classes()).toContain('frozen')
        const fundRowEl = fundRow(w2, 'acc_a')
        expect(allRowCellKeys(fundRowEl, 'funds')).toEqual(['fundAccount'])
        expect(fundRowEl.findAll('td')).toHaveLength(1)
        expect(cell(fundRowEl, 'funds', 'fundAccount').classes()).toContain('frozen')
        w2.unmount()
      })
    })

    // ===== #1304：核心首列 500 字重测宽与截断同源（父 spec #1302）=====
    describe('#1304 核心首列 500 字重测宽与截断同源', () => {
      /**
       * 与真实 canvas 同形的字重敏感测宽：仪表盘表头 11px / 500 每字符 10、
       * 核心首列 500 15px 每字符 12、普通单元格 400 15px 每字符 8。
       */
      const perChar = (font: string): number => (
        font.startsWith('500 15px') ? 12 : font.startsWith('400 15px') ? 8 : 10
      )

      it('长合约 / 长账户按实际 500 字重测宽（不再按 400 偏窄）+ 截断时 title 给全文；400 普通列仍按 400', async () => {
        const longText = 'x'.repeat(52)
        // 52 ASCII：400 测宽 = 416 + 24 = 440（恰好放下，旧行为）；500 = 624 + 24 = 648 → 封顶 640，
        // 且 640 - 24 = 616 < 624 → 截断、title 必须给全文。
        const originalCreateElement = document.createElement.bind(document)
        const context = { font: '', measureText: (_text: string) => ({ width: 0 }) }
        context.measureText = vi.fn((text: string) => ({ width: text.length * perChar(context.font) }))
        const getContext = vi.fn(() => context)
        const createElementSpy = vi.spyOn(document, 'createElement').mockImplementation(((
          tag: string, options?: ElementCreationOptions,
        ) => {
          if (tag === 'canvas') return { getContext } as unknown as HTMLCanvasElement
          return originalCreateElement(tag, options)
        }) as typeof document.createElement)
        vi.stubGlobal('navigator', { userAgent: 'Mozilla/5.0 (X11; Linux x86_64) Chrome/131.0' })
        try {
          vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
            position({ instrument_id: longText }),
          ]))
          vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
            order({ order_id: 51, instrument_id: longText, strategy_id: 's'.repeat(30), sort_key: '001' }),
          ]))
          vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse(
            [account({ account_id: 'acc_a' })], { online_accounts: ['acc_a'] }))
          vi.mocked(tdApi.listAccounts).mockResolvedValue({
            available: true,
            accounts: [{ account_id: 'acc_a', account_name: longText, gateway: 'dztd_ctp', enabled: true }],
          })
          setAlertsPayload()
          const w = await mountDashboard()

          // 持仓合约代码（核心首列 500）：宽度按 500 测得 640，截断时 title 给全文
          expect(headWidth(w, 'positions', 'instrument')).toBe(640)
          const positionRow = w.get('[data-test="position-row"]')
          // 持仓核心列的数据格钩子是 `position-row-<key>`（不是 dashboard-positions-cell-<key>）
          expect(positionRow.get('[data-test="position-row-instrument"]').attributes('title')).toBe(longText)
          // 委托合约（核心首列 500）：状态图标字形 + 两空格 + 合约文本同样按 500 测宽
          expect(headWidth(w, 'orders', 'orderContract')).toBe(640)
          const orderRow = w.get('[data-test="dashboard-order-row"]')
          expect(cell(orderRow, 'orders', 'orderContract').attributes('title')).toBe(longText)
          // 资金账户（核心首列 500）：长展示名按 500 测得 640（不再按 400 压到 440）；title 仍是 account_id（ADR 0056）
          expect(headWidth(w, 'funds', 'fundAccount')).toBe(640)
          const fundRowEl = fundRow(w, 'acc_a')
          expect(cell(fundRowEl, 'funds', 'fundAccount').get('.ds-table__cell-text').text()).toBe(longText)
          expect(cell(fundRowEl, 'funds', 'fundAccount').attributes('title')).toBe('acc_a')
          // 400 普通列仍按 400 测宽：策略ID列 30 ASCII = 240 + 24 = 264（若误用 500 会变成 384）
          expect(headWidth(w, 'orders', 'source')).toBe(264)
          w.unmount()
        } finally {
          createElementSpy.mockRestore()
          vi.unstubAllGlobals()
        }
      })
    })

    // ===== #1177：仪表盘持仓表列定制（账户 + 12 多空列可调；核心列与操作列固定）=====
    describe('#1177 仪表盘持仓表列定制（13 可调列 / 固定核心列）', () => {
      /** 含一多一空两条持仓行（单合约轧差成一行；#1177 列值断言共用） */
      function mockLongShortPositions(): void {
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          position({
            instrument_id: 'rb2601', direction: 'Long', volume: 5, today_volume: 2, yd_volume: 3,
            frozen_volume: 1, open_price: 3488.26, price: 3512.35, price_decimals: 1, seq: 10,
          }),
          position({
            instrument_id: 'rb2601', direction: 'Short', volume: 2, today_volume: 1, yd_volume: 1,
            frozen_volume: 0, open_price: 3490.6, price: 3500, price_decimals: 0, seq: 11,
          }),
        ]))
      }

      it('工具条 / 对话框：无「详情」勾选；「列」入口同型；13 列 / 12 多空默认未勾选；核心列与「操作」不在对话框', async () => {
        const w = await mountDashboard()
        const positionPanel = w.get('.dashboard-panel--position')
        expect(positionPanel.find('[data-test="position-detail-toggle"]').exists()).toBe(false)
        expect(positionPanel.get('.dashboard-panel__tools').text()).not.toContain('详情')
        const button = positionPanel.get('.dashboard-panel__tools [data-test="dashboard-positions-open-column-settings"]')
        expect(button.text()).toBe('列')
        expect(button.attributes('aria-label')).toBe('列设置：显示与顺序')

        await openSettings(w, 'positions')
        expect(bodyDom().get('.ds-dialog__title').text()).toBe('列设置')
        expect(bodyDom().get('.td-columns__intro').text()).toBe(DASHBOARD_INTRO)
        expect(bodyDom().get('.td-columns__intro').text()).not.toContain('导出')
        expect(dialogColumnKeys()).toEqual([...POSITION_COLUMN_KEYS])
        expect(dialogColumnLabels()).toEqual([...POSITION_COLUMN_LABELS])
        expect((bodyDom().get('[data-test="td-column-visible-account"]').element as HTMLInputElement).checked).toBe(true)
        for (const key of POSITION_DETAIL_KEYS) {
          expect((bodyDom().get(`[data-test="td-column-visible-${key}"]`).element as HTMLInputElement).checked)
            .toBe(false)
        }
        // 固定核心列与管理员「操作」列不进对话框、不可隐藏 / 调整列顺序
        expect(dialogColumnKeys()).not.toContain('contract')
        expect(dialogColumnKeys()).not.toContain('action')
        for (const label of ['合约代码', '持仓差值', '账户净仓', '策略净仓', '操作']) {
          expect(dialogColumnLabels()).not.toContain(label)
        }
        expect(bodyDom().find('[data-test="td-column-row-contract"]').exists()).toBe(false)
        expect(bodyDom().find('[data-test="td-column-row-action"]').exists()).toBe(false)
        await closeSettings()
        w.unmount()
      })

      it('默认渲染：admin 6 列（核心 4 + 账户 + 操作）、非 admin 5 列；12 多空列不渲染；行 td 6 / 5（含合成行）', async () => {
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([position()]))
        const w = await mountDashboard()
        expect(w.get('.dashboard-panel--position thead tr').findAll('th').map(th => th.text()))
          .toEqual(['合约代码', '持仓差值', '账户净仓', '策略净仓', '账户', '操作'])
        expect(headKeys(w, 'positions')).toEqual(['account'])
        const row = w.get('[data-test="position-row"]')
        expect(row.findAll('td')).toHaveLength(6)
        expect(row.findAll('td')[4]!.attributes('data-test')).toBe('dashboard-positions-cell-account')
        expect(w.get('.dashboard-panel--position').text()).not.toContain('多总')
        expect(w.get('.dashboard-panel--position').text()).not.toContain('空冻结')
        w.unmount()

        // 非 admin：核心 4 + 账户 = 5 列；策略单边合成行默认 5 格（无操作列、12 多空列默认隐藏）
        useAuthStore().user!.role = 'user'
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([]))
        setAlertsPayload({
          positions: [alertsEntry({
            account_id: 'acc_a', instrument_id: 'cu2601', actual_net: 0, strategy_net: 2,
            position_diff: -2, status: 'mismatched',
          })],
        })
        const w2 = await mountDashboard()
        expect(w2.get('.dashboard-panel--position thead tr').findAll('th').map(th => th.text()))
          .toEqual(['合约代码', '持仓差值', '账户净仓', '策略净仓', '账户'])
        const synthetic = w2.get('[data-test="position-row"][data-position-kind="synthetic"]')
        expect(synthetic.findAll('td')).toHaveLength(5)
        w2.unmount()
      })

      it('显隐：勾选 12 个多空列后 18 列且取值逐字一致；隐藏 account / 某多空列真正不渲染、对话框仍可勾回', async () => {
        mockLongShortPositions()
        const w = await mountDashboard()
        await openSettings(w, 'positions')
        expect((bodyDom().get('[data-test="td-column-visible-account"]').element as HTMLInputElement).checked).toBe(true)
        for (const key of POSITION_DETAIL_KEYS) {
          expect((bodyDom().get(`[data-test="td-column-visible-${key}"]`).element as HTMLInputElement).checked)
            .toBe(false)
        }
        await togglePositionColumnsInDialog(POSITION_DETAIL_KEYS)
        expect(w.get('.dashboard-panel--position thead tr').findAll('th').map(th => th.text()))
          .toEqual(['合约代码', '持仓差值', '账户净仓', '策略净仓', ...POSITION_COLUMN_LABELS, '操作'])
        expect(headKeys(w, 'positions')).toEqual([...POSITION_COLUMN_KEYS])
        const row = w.get('[data-test="position-row"]')
        expect(row.findAll('td')).toHaveLength(18)
        expect(row.findAll('td.position-detail-col').map(cell => cell.text())).toEqual([
          '5', '2', '3', '1', '3488.3', '3512.3',
          '2', '1', '1', '0', '3491', '3500',
        ])
        // 隐藏 account 列：表头 17、数据格随之消失、对话框仍列出可勾回
        await bodyDom().get('[data-test="td-column-visible-account"]').trigger('change')
        await nextTick()
        expect(w.find('[data-test="dashboard-positions-head-account"]').exists()).toBe(false)
        expect(w.find('[data-test="dashboard-positions-cell-account"]').exists()).toBe(false)
        expect(w.get('.dashboard-panel--position thead tr').findAll('th')).toHaveLength(17)
        expect(bodyDom().find('[data-test="td-column-row-account"]').exists()).toBe(true)
        expect((bodyDom().get('[data-test="td-column-visible-account"]').element as HTMLInputElement).checked).toBe(false)
        // 隐藏某多空列（多总）：表头 / 数据行都移除
        await bodyDom().get('[data-test="td-column-visible-longTotal"]').trigger('change')
        await nextTick()
        expect(w.find('[data-test="dashboard-positions-head-longTotal"]').exists()).toBe(false)
        expect(w.find('[data-test="dashboard-positions-cell-longTotal"]').exists()).toBe(false)
        expect(w.get('.dashboard-panel--position thead tr').findAll('th')).toHaveLength(16)
        // 勾回后恢复 18 列
        await bodyDom().get('[data-test="td-column-visible-account"]').trigger('change')
        await bodyDom().get('[data-test="td-column-visible-longTotal"]').trigger('change')
        await nextTick()
        expect(w.get('.dashboard-panel--position thead tr').findAll('th')).toHaveLength(18)
        await closeSettings()
        w.unmount()
      })

      it('空态 colspan 跟随可见列：显示 12 列 → 18；隐藏递减；全隐藏 13 可调列 → 核心 4 + 操作 1 = 5 且保底 ≥1；勾回恢复', async () => {
        const w = await mountDashboard()
        expect(w.get('[data-test="position-empty"]').attributes('colspan')).toBe('6')
        await openSettings(w, 'positions')
        await togglePositionColumnsInDialog(POSITION_DETAIL_KEYS)
        expect(w.get('[data-test="position-empty"]').attributes('colspan')).toBe('18')
        await bodyDom().get('[data-test="td-column-visible-account"]').trigger('change')
        await nextTick()
        expect(w.get('[data-test="position-empty"]').attributes('colspan')).toBe('17')
        await bodyDom().get('[data-test="td-column-visible-longTotal"]').trigger('change')
        await nextTick()
        expect(w.get('[data-test="position-empty"]').attributes('colspan')).toBe('16')
        // 再隐藏其余 11 个多空列 → 13 个可调列全隐藏
        await togglePositionColumnsInDialog(POSITION_DETAIL_KEYS.filter(key => key !== 'longTotal'))
        expect(w.get('[data-test="position-empty"]').attributes('colspan')).toBe('5')
        expect(Number(w.get('[data-test="position-empty"]').attributes('colspan'))).toBeGreaterThanOrEqual(1)
        // 勾回 account + 12 多空列 → 18
        await bodyDom().get('[data-test="td-column-visible-account"]').trigger('change')
        await togglePositionColumnsInDialog(POSITION_DETAIL_KEYS)
        expect(w.get('[data-test="position-empty"]').attributes('colspan')).toBe('18')
        await closeSettings()
        w.unmount()
      })

      it('排序只在 13 列内部：longTotal 上移到 account 之前；核心 4 列恒在前、操作列恒在后；核心列不进对话框', async () => {
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([position()]))
        const w = await mountDashboard()
        await openSettings(w, 'positions')
        for (const label of ['合约代码', '持仓差值', '账户净仓', '策略净仓', '操作']) {
          expect(dialogColumnLabels()).not.toContain(label)
        }
        // 先勾出多总（默认隐藏），再上移到账户之前：排序只在 13 列内部生效
        await togglePositionColumnsInDialog(['longTotal'])
        await bodyDom().get('[data-test="td-column-up-longTotal"]').trigger('click')
        await nextTick()
        const movedOrder = ['longTotal', 'account', ...POSITION_DETAIL_KEYS.slice(1)]
        expect(dialogColumnKeys()).toEqual(movedOrder)
        expect(dialogColumnLabels()).toEqual(['多总', '账户', ...POSITION_DETAIL_LABELS.slice(1)])
        expect(headKeys(w, 'positions')).toEqual(['longTotal', 'account'])
        expect(w.get('.dashboard-panel--position thead tr').findAll('th').map(th => th.text()))
          .toEqual(['合约代码', '持仓差值', '账户净仓', '策略净仓', '多总', '账户', '操作'])
        const row = w.get('[data-test="position-row"]')
        const tds = row.findAll('td')
        expect(tds).toHaveLength(7)
        expect(tds[4]!.attributes('data-test')).toBe('dashboard-positions-cell-longTotal')
        expect(tds[5]!.attributes('data-test')).toBe('dashboard-positions-cell-account')
        expect(tds[6]!.classes()).toContain('dashboard-panel__op-col')
        // 核心 4 列仍固定在可调列之前（#1231 双冻结：第 1 列 frozen、第 2 列 frozen frozen-last、
        // 后两列不冻结），操作列仍在最后
        const sortedHeads = w.get('.dashboard-panel--position thead tr').findAll('th')
        expect(sortedHeads[0]!.classes()).toEqual(expect.arrayContaining(['frozen', 'dashboard-panel__th']))
        expect(sortedHeads[0]!.classes()).not.toContain('frozen-last')
        expect(sortedHeads[1]!.classes())
          .toEqual(expect.arrayContaining(['frozen', 'frozen-last', 'dashboard-panel__th']))
        expect(sortedHeads[2]!.classes()).not.toContain('frozen')
        expect(sortedHeads[3]!.classes()).not.toContain('frozen')
        expect(sortedHeads[6]!.classes())
          .toContain('dashboard-panel__op-col')
        await closeSettings()
        w.unmount()
      })

      it('恢复默认 + toast 撤销：恢复默认立即回默认（仅账户可见 / 顺序默认 / 宽度清空），撤销回到恢复前', async () => {
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([position()]))
        const w = await mountDashboard()
        expect(headWidth(w, 'positions', 'account'))
          .toBe(expectedAdaptiveWidth('账户', ['acc_a'], 0, SORT_HEADER_EXTRA_WIDTH))

        await openSettings(w, 'positions')
        await togglePositionColumnsInDialog(POSITION_DETAIL_KEYS)
        await bodyDom().get('[data-test="td-column-visible-account"]').trigger('change')
        await bodyDom().get('[data-test="td-column-up-longTotal"]').trigger('click')
        await nextTick()
        const previousOrder = ['longTotal', 'account', ...POSITION_DETAIL_KEYS.slice(1)]
        const previousVisible = previousOrder.filter(key => key !== 'account')
        expect(dialogColumnKeys()).toEqual(previousOrder)
        await closeSettings()

        const defaultLongTotalWidth = expectedAdaptiveWidth('多总', ['2'], 0, SORT_HEADER_EXTRA_WIDTH)
        await w.get('[data-test="dashboard-positions-resize-longTotal"]').trigger('keydown', { key: 'ArrowRight' })
        await nextTick()
        const widerLongTotalWidth = defaultLongTotalWidth + COLUMN_WIDTH_STEP
        expect(headWidth(w, 'positions', 'longTotal')).toBe(widerLongTotalWidth)

        await openSettings(w, 'positions')
        await bodyDom().get('[data-test="td-column-restore-defaults"]').trigger('click')
        await nextTick()
        // 直接执行：仍只有 1 个对话框；回到默认（12 多空隐藏、顺序默认、宽度清空）
        expect(bodyDom().findAll('[role="dialog"]')).toHaveLength(1)
        expect(dialogColumnKeys()).toEqual([...POSITION_COLUMN_KEYS])
        expect(dialogColumnLabels()).toEqual([...POSITION_COLUMN_LABELS])
        expect(headKeys(w, 'positions')).toEqual(['account'])
        expect(w.find('[data-test="dashboard-positions-head-longTotal"]').exists()).toBe(false)
        expect(headWidth(w, 'positions', 'account'))
          .toBe(expectedAdaptiveWidth('账户', ['acc_a'], 0, SORT_HEADER_EXTRA_WIDTH))
        expect(stateMap()['dashboard:positions']).toMatchObject({
          version: TABLE_COLUMN_STATE_VERSION,
          order: [...POSITION_COLUMN_KEYS],
          visible: ['account'],
          widths: {},
        })
        // toast 回执 + 「撤销」回到恢复前
        const toast = useToastStore()
        expect(toast.items).toHaveLength(1)
        const item = toast.items[0]!
        expect(item.message).toBe('已恢复默认列设置')
        expect(item.action?.label).toBe('撤销')
        toast.runAction(item.id)
        await nextTick()
        expect(dialogColumnKeys()).toEqual(previousOrder)
        expect(headKeys(w, 'positions')).toEqual(previousVisible)
        expect(headWidth(w, 'positions', 'longTotal')).toBe(widerLongTotalWidth)
        expect(stateMap()['dashboard:positions']).toMatchObject({
          order: previousOrder,
          visible: previousVisible,
          widths: { longTotal: widerLongTotalWidth },
        })
        expect(toast.items).toHaveLength(0)
        await closeSettings()
        w.unmount()
      })

      it('重置列宽：覆盖后按钮可点，点击回自适应并保留顺序 / 显隐；列宽只写本地、不上行', async () => {
        loginAs(7)
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([position()]))
        const w = await mountDashboard()
        await flushPromises()
        const adaptive = expectedAdaptiveWidth('多总', ['2'], 0, SORT_HEADER_EXTRA_WIDTH)
        // 表头「多总」26px + 24 内边距 = 50 → 64 下限
        expect(adaptive).toBe(64)
        await openSettings(w, 'positions')
        await togglePositionColumnsInDialog(['longTotal'])
        await flushPromises()
        expect(bodyDom().get('[data-test="td-column-reset-widths"]').attributes('disabled')).toBeDefined()
        // 首次改列：PUT 只含 order / visible（无 widths）
        expect(userPreferencesApi.put).toHaveBeenCalledTimes(1)
        const [key, patch] = vi.mocked(userPreferencesApi.put).mock.calls[0] as [string, Record<string, unknown>]
        expect(key).toBe('table-column-state')
        expect(patch).toEqual({
          'dashboard:positions': { order: [...POSITION_COLUMN_KEYS], visible: ['account', 'longTotal'] },
        })
        expect(JSON.stringify(patch)).not.toContain('widths')
        vi.mocked(userPreferencesApi.put).mockClear()
        await closeSettings()
        expect(headWidth(w, 'positions', 'longTotal')).toBe(adaptive)

        await w.get('[data-test="dashboard-positions-resize-longTotal"]').trigger('keydown', { key: 'ArrowRight' })
        await flushPromises()
        expect(headWidth(w, 'positions', 'longTotal')).toBe(adaptive + COLUMN_WIDTH_STEP)
        expect(stateMap(':7')['dashboard:positions']!.widths).toEqual({ longTotal: adaptive + COLUMN_WIDTH_STEP })
        expect(userPreferencesApi.put).not.toHaveBeenCalled()

        await openSettings(w, 'positions')
        const resetButton = bodyDom().get('[data-test="td-column-reset-widths"]')
        expect(resetButton.attributes('disabled')).toBeUndefined()
        await resetButton.trigger('click')
        await flushPromises()
        expect(headWidth(w, 'positions', 'longTotal')).toBe(adaptive)
        expect(stateMap(':7')['dashboard:positions']!.widths).toEqual({})
        // 顺序 / 显隐保留
        expect(headKeys(w, 'positions')).toEqual(['account', 'longTotal'])
        expect(dialogColumnKeys()).toEqual([...POSITION_COLUMN_KEYS])
        expect(stateMap(':7')['dashboard:positions']!.visible).toEqual(['account', 'longTotal'])
        expect(userPreferencesApi.put).not.toHaveBeenCalled()
        await closeSettings()
        w.unmount()
      })

      it('列宽引擎：可调列同宽 + 文本容器 max-width = 宽 - 24；自定义展示名时 account td title 恒为 account_id；核心列同带锚点 / 手柄', async () => {
        const longName = '超长账户展示名称'.repeat(10)
        vi.mocked(tdApi.listAccounts).mockResolvedValue({
          available: true,
          accounts: [{ account_id: 'acc_a', account_name: longName, gateway: 'dztd_ctp', enabled: true }],
        })
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          position({
            instrument_id: 'rb2601', direction: 'Long', volume: 5, today_volume: 2, yd_volume: 3,
            frozen_volume: 1, open_price: 3488.26, price: 3512.35, price_decimals: 1, seq: 10,
          }),
        ]))
        const w = await mountDashboard()
        await openSettings(w, 'positions')
        await togglePositionColumnsInDialog(POSITION_DETAIL_KEYS)
        await closeSettings()

        const row = w.get('[data-test="position-row"]')
        // account 展示名 80 全角 → 封顶 640；title 仍是 account_id（ADR 0056 / #470 AC3）
        expect(headWidth(w, 'positions', 'account')).toBe(640)
        const accountCell = cell(row, 'positions', 'account')
        expect(accountCell.find('.ds-table__cell-text').text()).toBe(longName)
        expect(accountCell.attributes('title')).toBe('acc_a')
        expect(row.findAll('td')[4]!.attributes('data-test')).toBe('dashboard-positions-cell-account')

        // 关键列按独立 oracle 断言（只按表头 + 行内容 + 排序按钮 12px 预留，无类型基线）
        expect(headWidth(w, 'positions', 'longTotal'))
          .toBe(expectedAdaptiveWidth('多总', ['5'], 0, SORT_HEADER_EXTRA_WIDTH))
        // 表头 26 + 12 + 24 = 62 → 64 下限
        expect(headWidth(w, 'positions', 'longTotal')).toBe(64)
        expect(headWidth(w, 'positions', 'longOpenPrice'))
          .toBe(expectedAdaptiveWidth('多开仓均价', ['3488.3'], 0, SORT_HEADER_EXTRA_WIDTH))
        // 表头 5 汉字 65 + 12 + 24 = 101
        expect(headWidth(w, 'positions', 'longOpenPrice')).toBe(101)
        expect(headWidth(w, 'positions', 'shortPrice'))
          .toBe(expectedAdaptiveWidth('空持仓均价', ['3500'], 0, SORT_HEADER_EXTRA_WIDTH))
        expect(headWidth(w, 'positions', 'shortPrice')).toBe(101)

        const allHeads = w.get('.dashboard-panel--position thead tr').findAll('th')
        expect(allHeads).toHaveLength(18)
        // #1231：核心 4 列同样带 dashboard-panel__th 锚点与共享手柄（13 可调 + 4 核心 = 17）
        expect(w.findAll('.dashboard-panel--position thead th.dashboard-panel__th')).toHaveLength(17)
        for (const coreTh of allHeads.slice(0, 4)) {
          expect(coreTh.classes()).toContain('dashboard-panel__th')
          expect(coreTh.findAll('.ds-col-resizer')).toHaveLength(1)
        }
        expect(allHeads[allHeads.length - 1]!.classes()).toContain('dashboard-panel__op-col')
        expect(allHeads[allHeads.length - 1]!.find('.ds-col-resizer').exists()).toBe(false)

        for (const key of POSITION_COLUMN_KEYS) {
          const label = POSITION_COLUMN_LABELS[POSITION_COLUMN_KEYS.indexOf(key)]!
          const width = headWidth(w, 'positions', key)
          const th = w.get(`[data-test="dashboard-positions-head-${key}"]`)
          expect(th.attributes('title')).toBe(label)
          expect(th.attributes('data-test')).toBe(`dashboard-positions-head-${key}`)
          const resizer = th.get(`[data-test="dashboard-positions-resize-${key}"]`)
          expect(resizer.attributes('aria-valuenow')).toBe(String(width))
          expect((cell(row, 'positions', key).element as HTMLElement).style.width).toBe(`${width}px`)
          const headWrap = th.get('.ds-table__cell-text')
          const cellWrap = cell(row, 'positions', key).get('.ds-table__cell-text')
          expect((headWrap.element as HTMLElement).style.maxWidth).toBe(`${width - 24}px`)
          expect((cellWrap.element as HTMLElement).style.maxWidth).toBe(`${width - 24}px`)
        }
        // 未截断的多空列无 td title（不压掉行级 title）；账户列有 account_id
        expect(cell(row, 'positions', 'longTotal').attributes('title')).toBeUndefined()
        expect(row.attributes('title')).toBe('双击或按 Enter 打开下单板（预填平仓单）')
        w.unmount()
      })

      it('自适应宽按完整已加载行测量：「隐藏匹配行」过滤掉的行也参与列宽', async () => {
        // ag2601 多空锁仓（净仓 0 → 勾选「隐藏匹配行」后隐藏），但多总量 15 位把「多总」列撑宽
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          position({ instrument_id: 'rb2601', direction: 'Long', volume: 2, seq: 10 }),
          position({ instrument_id: 'ag2601', direction: 'Long', volume: 123456789012345, seq: 11 }),
          position({ instrument_id: 'ag2601', direction: 'Short', volume: 123456789012345, seq: 12 }),
        ]))
        const w = await mountDashboard()
        await openSettings(w, 'positions')
        await togglePositionColumnsInDialog(['longTotal'])
        await closeSettings()
        const expected = expectedAdaptiveWidth('多总', ['2', '123456789012345'], 0, SORT_HEADER_EXTRA_WIDTH)
        expect(expected).toBe(144)
        expect(headWidth(w, 'positions', 'longTotal')).toBe(expected)
        expect(w.get('.dashboard-panel--position').text()).toContain('ag2601')

        await w.get('[data-test="position-hide-matched"]').setValue(true)
        expect(w.get('.dashboard-panel--position').text()).not.toContain('ag2601')
        expect(headWidth(w, 'positions', 'longTotal')).toBe(expected)
        w.unmount()
      })

      it('持久化与同步：首次改列写本地 dashboard:positions 并只上行 order / visible（无 widths）；加宽只本地；不串台资金 / 委托', async () => {
        loginAs(7)
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([position()]))
        const w = await mountWithRows()
        await flushPromises()
        await openSettings(w, 'positions')
        await togglePositionColumnsInDialog(['longTotal'])
        await flushPromises()
        expect(stateMap(':7')['dashboard:positions']).toMatchObject({
          version: TABLE_COLUMN_STATE_VERSION,
          order: [...POSITION_COLUMN_KEYS],
          visible: ['account', 'longTotal'],
          widths: {},
        })
        expect(stateMap(':7')['dashboard:funds']).toBeUndefined()
        expect(stateMap(':7')['dashboard:orders']).toBeUndefined()
        expect(userPreferencesApi.put).toHaveBeenCalledTimes(1)
        const [key, patch] = vi.mocked(userPreferencesApi.put).mock.calls[0] as [string, Record<string, unknown>]
        expect(key).toBe('table-column-state')
        expect(patch).toEqual({
          'dashboard:positions': { order: [...POSITION_COLUMN_KEYS], visible: ['account', 'longTotal'] },
        })
        expect(JSON.stringify(patch)).not.toContain('widths')
        expect(patch).not.toHaveProperty('dashboard:funds')
        // 加宽只本地写，不上行
        vi.mocked(userPreferencesApi.put).mockClear()
        await closeSettings()
        const adaptive = expectedAdaptiveWidth('多总', ['2'], 0, SORT_HEADER_EXTRA_WIDTH)
        await w.get('[data-test="dashboard-positions-resize-longTotal"]').trigger('keydown', { key: 'ArrowRight' })
        await flushPromises()
        expect(userPreferencesApi.put).not.toHaveBeenCalled()
        expect(stateMap(':7')['dashboard:positions']!.widths).toEqual({ longTotal: adaptive + COLUMN_WIDTH_STEP })
        w.unmount()
      })

      it('远端投影 hydrate：顺序 / 显隐生效，缺失多空列按默认顺序补末尾且默认隐藏，未知列忽略，回声不 PUT', async () => {
        loginAs(7)
        mockRemote({
          'dashboard:positions': {
            version: TABLE_COLUMN_STATE_VERSION,
            order: ['longToday', 'account', 'bogus'],
            visible: ['account', 'longToday', 'bogus'],
          },
        })
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([position()]))
        const w = await mountDashboard()
        await flushPromises()
        await nextTick()

        const expectedOrder = [
          'longToday', 'account',
          ...POSITION_COLUMN_KEYS.filter(key => key !== 'account' && key !== 'longToday'),
        ]
        // 远端显式勾出的多空列（多今）显示；其余缺失的新列按默认顺序补末尾且保持隐藏
        expect(headKeys(w, 'positions')).toEqual(['longToday', 'account'])
        expect(w.find('[data-test="dashboard-positions-head-longToday"]').exists()).toBe(true)
        expect(w.find('[data-test="dashboard-positions-head-longTotal"]').exists()).toBe(false)
        expect(stateMap(':7')['dashboard:positions']).toMatchObject({
          order: expectedOrder,
          visible: ['longToday', 'account'],
        })
        expect(stateMap(':7')['dashboard:positions']!.order).not.toContain('bogus')
        expect(stateMap(':7')['dashboard:positions']!.visible).not.toContain('bogus')
        expect(w.find('[data-test="dashboard-positions-head-bogus"]').exists()).toBe(false)
        expect(userPreferencesApi.put).not.toHaveBeenCalled()
        // 对话框行序 = 生效顺序（缺失列补末尾），默认隐藏列仍可勾
        await openSettings(w, 'positions')
        expect(dialogColumnKeys()).toEqual(expectedOrder)
        expect((bodyDom().get('[data-test="td-column-visible-longToday"]').element as HTMLInputElement).checked)
          .toBe(true)
        expect((bodyDom().get('[data-test="td-column-visible-longTotal"]').element as HTMLInputElement).checked)
          .toBe(false)
        await closeSettings()
        w.unmount()
      })
    })

    // ===== #1231：持仓表两列冻结、动态偏移与固定核心列列宽引擎；#1305：不匹配图标改 warning-fill =====
    // 父 spec #1228；字面期望值独立于被测实现（复用 expectedAdaptiveWidth oracle，不调用新 helper）。
    describe('#1231/#1305 持仓表双列冻结、warning-fill 图标与固定核心列列宽', () => {
      const CORE_KEYS = ['instrument', 'diff', 'accountNet', 'strategyNet'] as const
      type CoreKey = (typeof CORE_KEYS)[number]
      const CORE_LABELS = ['合约代码', '持仓差值', '账户净仓', '策略净仓'] as const
      /** 核心列数据格 data-test 钩子（保持既有稳定选择器） */
      const CORE_CELL_TEST_IDS: Record<CoreKey, string> = {
        instrument: 'position-row-instrument',
        diff: 'position-row-diff',
        accountNet: 'position-row-net',
        strategyNet: 'position-row-strategy-net',
      }

      /** 独立 oracle：按表头 + 行文本 + 显式 minWidth（复用 expectedAdaptiveWidth，不调用引擎新函数）；核心列同为可排序列，含 12px 排序按钮预留 */
      function expectedCoreWidth(key: CoreKey, values: readonly string[]): number {
        return expectedAdaptiveWidth(CORE_LABELS[CORE_KEYS.indexOf(key)], values, 0, SORT_HEADER_EXTRA_WIDTH)
      }

      function cssOf(el: RowWrapper): CSSStyleDeclaration {
        return (el.element as HTMLElement).style
      }

      /** 冻结偏移内联 CSS 变量值（px 字符串；未绑定返回空串） */
      function offsetOf(el: RowWrapper): string {
        return cssOf(el).getPropertyValue('--frozen-column-offset')
      }

      function coreCell(row: RowWrapper, key: CoreKey): RowWrapper {
        return row.get(`[data-test="${CORE_CELL_TEST_IDS[key]}"]`)
      }

      function headOf(wrapper: DashboardWrapper, key: CoreKey): RowWrapper {
        return wrapper.get(`[data-test="dashboard-positions-head-${key}"]`)
      }

      function positionRowOf(wrapper: DashboardWrapper, instrument: string): RowWrapper {
        const match = wrapper.findAll('[data-test="position-row"]')
          .find(row => row.get('[data-test="position-row-instrument"]').text() === instrument)
        if (!match) throw new Error(`position row not found: ${instrument}`)
        return match
      }

      /** 挂载带一行已匹配评估（默认 rb2601 / 账户净仓 +2 / 策略净仓 +2 / 差值 0）的持仓表 */
      function mockMatchedPosition(instrument = 'rb2601'): void {
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          position({ account_id: 'acc_a', instrument_id: instrument, direction: 'Long', volume: 2, seq: 10 }),
        ]))
        setAlertsPayload({
          positions: [
            alertsEntry({
              account_id: 'acc_a', instrument_id: instrument,
              actual_net: 2, strategy_net: 2, position_diff: 0, status: 'matched',
            }),
          ],
        })
      }

      function seedPositionState(suffix: string, state: Record<string, unknown>): void {
        localStorage.setItem(`${TABLE_COLUMN_STATE_STORAGE_KEY}${suffix}`, JSON.stringify({
          'dashboard:positions': state,
        }))
      }

      it('两列冻结 + 动态偏移：首列 0px、第二列 = 首列当前引擎宽；键盘覆盖后偏移同步更新且第二列自身宽不变', async () => {
        mockMatchedPosition()
        const w = await mountDashboard()
        const headRow = w.get('.dashboard-panel--position thead tr')
        const heads = headRow.findAll('th')
        expect(heads.slice(0, 4).map(th => th.text())).toEqual([...CORE_LABELS])
        // 冻结口径：第 1 列 frozen、第 2 列 frozen frozen-last、后两列不冻结
        expect(heads[0]!.classes()).toContain('frozen')
        expect(heads[0]!.classes()).not.toContain('frozen-last')
        expect(heads[1]!.classes()).toEqual(expect.arrayContaining(['frozen', 'frozen-last']))
        expect(heads[2]!.classes()).not.toContain('frozen')
        expect(heads[3]!.classes()).not.toContain('frozen')
        expect(heads[2]!.classes()).toContain('dashboard-panel__th')
        expect(heads[3]!.classes()).toContain('dashboard-panel__th')

        const row = w.get('[data-test="position-row"]')
        expect(row.findAll('td')[0]!.attributes('data-test')).toBe('position-row-instrument')
        expect(coreCell(row, 'instrument').classes()).toContain('frozen')
        expect(coreCell(row, 'diff').classes()).toEqual(expect.arrayContaining(['frozen', 'frozen-last']))
        expect(coreCell(row, 'accountNet').classes()).not.toContain('frozen')
        expect(coreCell(row, 'strategyNet').classes()).not.toContain('frozen')

        // 默认自适应宽度（字面 + 独立 oracle；#1369 起表头 +12 排序按钮预留）
        const instrumentWidth = headWidth(w, 'positions', 'instrument')
        // 表头「合约代码」52 + 12 / 值 'rb2601' 48 → max 64 + 24 = 88
        expect(expectedCoreWidth('instrument', ['rb2601'])).toBe(88)
        expect(instrumentWidth).toBe(88)
        expect(pxOf(headOf(w, 'instrument'))).toBe(88)
        expect(pxOf(coreCell(row, 'instrument'))).toBe(88)
        // 表头「持仓差值」52 + 12 / 值 '0' 8 → max 64 + 24 = 88
        expect(expectedCoreWidth('diff', ['0'])).toBe(88)
        expect(headWidth(w, 'positions', 'diff')).toBe(88)
        expect(pxOf(headOf(w, 'diff'))).toBe(88)
        expect(pxOf(coreCell(row, 'diff'))).toBe(88)
        // 内联偏移变量：首列 0px、第二列 = 首列当前引擎宽；非冻结核心列不绑偏移变量
        expect(offsetOf(headOf(w, 'instrument'))).toBe('0px')
        expect(offsetOf(coreCell(row, 'instrument'))).toBe('0px')
        expect(offsetOf(headOf(w, 'diff'))).toBe('88px')
        expect(offsetOf(coreCell(row, 'diff'))).toBe('88px')
        expect(offsetOf(headOf(w, 'accountNet'))).toBe('')
        expect(offsetOf(coreCell(row, 'accountNet'))).toBe('')
        // 表头 title 为列标签
        expect(headOf(w, 'instrument').attributes('title')).toBe('合约代码')
        expect(headOf(w, 'diff').attributes('title')).toBe('持仓差值')

        // 键盘加宽首列 +16：首列宽 104，第二列偏移变量立即等于新宽，第二列自身宽度不变
        await w.get('[data-test="dashboard-positions-resize-instrument"]').trigger('keydown', { key: 'ArrowRight' })
        await flushPromises()
        const widened = instrumentWidth + COLUMN_WIDTH_STEP
        expect(widened).toBe(104)
        expect(headWidth(w, 'positions', 'instrument')).toBe(104)
        expect(pxOf(headOf(w, 'instrument'))).toBe(104)
        expect(pxOf(coreCell(row, 'instrument'))).toBe(104)
        expect(offsetOf(headOf(w, 'instrument'))).toBe('0px')
        expect(offsetOf(headOf(w, 'diff'))).toBe('104px')
        expect(offsetOf(coreCell(row, 'diff'))).toBe('104px')
        expect(headWidth(w, 'positions', 'diff')).toBe(88)
        expect(pxOf(headOf(w, 'diff'))).toBe(88)
        // sticky 类仍在
        expect(headOf(w, 'instrument').classes()).toContain('frozen')
        expect(headOf(w, 'diff').classes()).toEqual(expect.arrayContaining(['frozen', 'frozen-last']))
        expect(coreCell(row, 'diff').classes()).toEqual(expect.arrayContaining(['frozen', 'frozen-last']))
        expect(coreCell(row, 'instrument').classes()).toContain('frozen')
        // aria-valuenow 与渲染宽同源
        expect(w.get('[data-test="dashboard-positions-resize-instrument"]').attributes('aria-valuenow')).toBe('104')
        expect(w.get('[data-test="dashboard-positions-resize-diff"]').attributes('aria-valuenow')).toBe('88')
        w.unmount()
      })

      it('长 100+ 字符合约首列自适应变宽到上限 640：第二列偏移变量同步、截断 title 给全文、未截断不给 title、行级 title 保留', async () => {
        const longInstrument = 'IF2601'.repeat(17) // 102 字符
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          position({ account_id: 'acc_a', instrument_id: longInstrument, direction: 'Long', volume: 2, seq: 10 }),
        ]))
        setAlertsPayload({
          positions: [
            alertsEntry({
              account_id: 'acc_a', instrument_id: longInstrument,
              actual_net: 2, strategy_net: 2, position_diff: 0, status: 'matched',
            }),
          ],
        })
        const w = await mountDashboard()
        const expected = expectedCoreWidth('instrument', [longInstrument])
        expect(expected).toBe(640)
        expect(headWidth(w, 'positions', 'instrument')).toBe(expected)
        expect(offsetOf(headOf(w, 'diff'))).toBe('640px')
        expect(offsetOf(coreCell(w.get('[data-test="position-row"]'), 'diff'))).toBe('640px')
        expect(offsetOf(headOf(w, 'instrument'))).toBe('0px')
        // 截断判定：td title = 全文；文本容器 max-width = 宽 − 24；th 仅列标签
        const th = headOf(w, 'instrument')
        expect(th.text()).toBe('合约代码')
        expect((th.get('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe('616px')
        const row = w.get('[data-test="position-row"]')
        const td = coreCell(row, 'instrument')
        expect(td.attributes('title')).toBe(longInstrument)
        expect(cssOf(td).width).toBe('640px')
        expect((td.get('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe('616px')
        expect(row.attributes('title')).toBe('双击或按 Enter 打开下单板（预填平仓单）')
        // 冻结类在自适应/截断后仍在
        expect(th.classes()).toContain('frozen')
        expect(headOf(w, 'diff').classes()).toEqual(expect.arrayContaining(['frozen', 'frozen-last']))
        expect(coreCell(row, 'diff').classes()).toEqual(expect.arrayContaining(['frozen', 'frozen-last']))
        w.unmount()
      })

      it('不匹配图标：非零差值与 Unknown 方向改用内置 warning-fill 实心警示三角（12px，不是 Close / warning_line / 文本 ×），警示类/data-test/title/图标在左不变；合约格无图标', async () => {
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          position({ account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Long', volume: 2, seq: 10 }),
          position({ account_id: 'acc_a', instrument_id: 'ag2601', direction: 'Unknown', volume: 4, seq: 11 }),
        ]))
        setAlertsPayload({
          positions: [
            alertsEntry({
              account_id: 'acc_a', instrument_id: 'rb2601',
              actual_net: 2, strategy_net: 5, position_diff: 3, status: 'mismatched',
            }),
            alertsEntry({
              account_id: 'acc_a', instrument_id: 'ag2601',
              actual_net: null, strategy_net: 3, position_diff: null, status: 'mismatched',
              unknown_direction: true,
            }),
          ],
        })
        const w = await mountDashboard()

        // 非零差值行（diff-pos）
        const rbRow = positionRowOf(w, 'rb2601')
        const rbDiff = coreCell(rbRow, 'diff')
        expect(rbDiff.text()).toBe('+3')
        expect(rbDiff.text()).not.toContain('×')
        expect(rbDiff.classes()).toContain('diff-pos')
        expect(rbDiff.classes()).not.toContain('position-diff-warning')
        expect(rbDiff.attributes('title')).toBe('策略净仓 − 账户净仓 = +3（正=需买、负=需卖）')
        const rbWarning = rbDiff.get('[data-test="position-row-diff-warning"]')
        expect(rbWarning.classes()).toContain('position-diff-warning-icon')
        const rbIcon = rbWarning.get('.icon')
        const rbIconStyle = rbIcon.attributes('style') ?? ''
        expect(rbIconStyle).toContain('/icons/builtin/warning-fill.svg')
        expect(rbIconStyle).not.toContain('/icons/builtin/Close.svg')
        expect(rbIconStyle).not.toContain('warning_line')
        expect(rbIconStyle).toContain('width: 12px')
        expect(rbIconStyle).toContain('height: 12px')
        // 图标在差值文本左侧（DOM 顺序：图标 span 是文本容器首个子元素）
        expect(rbDiff.get('.ds-table__cell-text').element.firstElementChild)
          .toBe(rbWarning.element)
        // 合约代码格无该图标
        const rbInstrument = coreCell(rbRow, 'instrument')
        expect(rbInstrument.find('.position-diff-warning-icon').exists()).toBe(false)
        expect(rbInstrument.find('.icon').exists()).toBe(false)

        // Unknown 方向行（position-diff-warning）
        const agRow = positionRowOf(w, 'ag2601')
        const agDiff = coreCell(agRow, 'diff')
        expect(agDiff.text()).toBe('—')
        expect(agDiff.text()).not.toContain('×')
        expect(agDiff.classes()).toContain('position-diff-warning')
        expect(agDiff.classes()).not.toContain('diff-pos')
        expect(agDiff.classes()).not.toContain('diff-neg')
        expect(agDiff.attributes('title'))
          .toBe('该合约存在未知方向（Unknown）的持仓，按不匹配警示；无法计算持仓差值')
        const agWarning = agDiff.get('[data-test="position-row-diff-warning"]')
        expect(agWarning.classes()).toContain('position-diff-warning-icon')
        const agIconStyle = agWarning.get('.icon').attributes('style') ?? ''
        expect(agIconStyle).toContain('/icons/builtin/warning-fill.svg')
        expect(agIconStyle).not.toContain('/icons/builtin/Close.svg')
        expect(agIconStyle).not.toContain('warning_line')
        expect(agIconStyle).toContain('width: 12px')
        expect(agIconStyle).toContain('height: 12px')
        expect(agDiff.get('.ds-table__cell-text').element.firstElementChild).toBe(agWarning.element)
        expect(agRow.get('[data-test="position-row-instrument"]').find('.icon').exists()).toBe(false)
        w.unmount()
      })

      it('无预警图标：评估未到达 / 匹配 / 评估缺失 / status=unknown / 未就绪均不渲染（触发条件不变）', async () => {
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          position({ account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Long', volume: 2, seq: 10 }),
          position({ account_id: 'acc_a', instrument_id: 'ag2601', direction: 'Short', volume: 3, seq: 11 }),
          position({ account_id: 'acc_a', instrument_id: 'cu2601', direction: 'Long', volume: 1, seq: 12 }),
        ]))
        // 评估未到达（payload 为 null）：两列 —、无图标
        const w0 = await mountDashboard()
        expect(w0.find('[data-test="position-row-diff-warning"]').exists()).toBe(false)
        expect(w0.get('[data-test="position-row-diff"]').text()).toBe('—')
        w0.unmount()

        // 匹配 / status=unknown / 缺失条目
        setAlertsPayload({
          positions: [
            alertsEntry({
              account_id: 'acc_a', instrument_id: 'rb2601',
              actual_net: 2, strategy_net: 2, position_diff: 0, status: 'matched',
            }),
            alertsEntry({
              account_id: 'acc_a', instrument_id: 'ag2601',
              actual_net: null, strategy_net: 0, position_diff: null, status: 'unknown',
            }),
          ],
        })
        const w1 = await mountDashboard()
        for (const instrument of ['rb2601', 'ag2601', 'cu2601']) {
          expect(positionRowOf(w1, instrument).find('[data-test="position-row-diff-warning"]').exists())
            .toBe(false)
        }
        w1.unmount()

        // 评估未就绪
        setAlertsPayload({
          positions_ready: false,
          positions: [
            alertsEntry({
              account_id: 'acc_a', instrument_id: 'rb2601',
              actual_net: 2, strategy_net: 2, position_diff: 0, status: 'matched',
            }),
          ],
        })
        const w2 = await mountDashboard()
        expect(w2.find('[data-test="position-row-diff-warning"]').exists()).toBe(false)
        expect(w2.get('[data-test="position-row-diff"]').text()).toBe('—')
        w2.unmount()
      })

      it('账户列唯一（无额外账户 ID / 名称列）：有展示名显示名称、空名回落 account_id、title 恒为 account_id', async () => {
        vi.mocked(tdApi.listAccounts).mockResolvedValue({
          available: true,
          accounts: [
            { account_id: 'acc_a', account_name: '主账户', gateway: 'dztd_ctp', enabled: true },
            { account_id: 'acc_b', account_name: '', gateway: 'dztd_ctp', enabled: true },
          ],
        })
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          position({ account_id: 'acc_a', instrument_id: 'rb2601', seq: 10 }),
          position({ account_id: 'acc_b', instrument_id: 'ag2601', seq: 11 }),
        ], { online_accounts: ['acc_a', 'acc_b'] }))
        const w = await mountDashboard()
        const headers = w.get('.dashboard-panel--position thead tr').findAll('th').map(th => th.text())
        // 仅一列账户：默认表头精确 6 列，没有额外「账户 ID / 账户名称」列
        expect(headers).toEqual(['合约代码', '持仓差值', '账户净仓', '策略净仓', '账户', '操作'])
        expect(headers.filter(label => label === '账户')).toHaveLength(1)
        expect(headers).not.toContain('账户 ID')
        expect(headers).not.toContain('账户名称')
        expect(w.findAll('[data-test="dashboard-positions-head-account"]')).toHaveLength(1)
        expect(w.find('[data-test="dashboard-positions-head-accountId"]').exists()).toBe(false)
        expect(w.find('[data-test="dashboard-positions-head-accountName"]').exists()).toBe(false)

        const rowA = w.get('.dashboard-panel--position tr[data-account-id="acc_a"]')
        const accountA = rowA.get('[data-test="dashboard-positions-cell-account"]')
        expect(accountA.text()).toBe('主账户')
        expect(accountA.attributes('title')).toBe('acc_a')
        const rowB = w.get('.dashboard-panel--position tr[data-account-id="acc_b"]')
        const accountB = rowB.get('[data-test="dashboard-positions-cell-account"]')
        expect(accountB.text()).toBe('acc_b')
        expect(accountB.attributes('title')).toBe('acc_b')
        w.unmount()
      })

      it('字体与语义类：首列数据格含 cell-text + dashboard-panel__cell-strong，其余数据格不含；diff-pos/diff-neg/position-diff-warning/cell-muted/离线弱化按既有条件', async () => {
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          position({ account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Long', volume: 2, seq: 10 }),
          position({ account_id: 'acc_a', instrument_id: 'ag2601', direction: 'Short', volume: 3, seq: 11 }),
          position({ account_id: 'acc_a', instrument_id: 'cu2601', direction: 'Unknown', volume: 4, seq: 12 }),
          position({ account_id: 'acc_b', instrument_id: 'al2601', direction: 'Long', volume: 2, seq: 13 }),
        ], { online_accounts: ['acc_a'] }))
        applyTdAccountState('acc_a', 'Ready')
        applyTdAccountState('acc_b', 'Disconnected')
        setAlertsPayload({
          positions: [
            alertsEntry({
              account_id: 'acc_a', instrument_id: 'rb2601',
              actual_net: 2, strategy_net: 5, position_diff: 3, status: 'mismatched',
            }),
            alertsEntry({
              account_id: 'acc_a', instrument_id: 'ag2601',
              actual_net: -3, strategy_net: 0, position_diff: -3, status: 'mismatched',
            }),
            alertsEntry({
              account_id: 'acc_a', instrument_id: 'cu2601',
              actual_net: null, strategy_net: 3, position_diff: null, status: 'mismatched',
              unknown_direction: true,
            }),
            alertsEntry({
              account_id: 'acc_b', instrument_id: 'al2601',
              actual_net: 2, strategy_net: 2, position_diff: 0, status: 'matched',
            }),
          ],
        })
        const w = await mountDashboard()

        const rbRow = positionRowOf(w, 'rb2601')
        const instrumentTd = coreCell(rbRow, 'instrument')
        expect(instrumentTd.classes()).toEqual(expect.arrayContaining(['cell-text', 'dashboard-panel__cell-strong']))
        for (const testId of [
          'position-row-diff', 'position-row-net', 'position-row-strategy-net',
          'dashboard-positions-cell-account',
        ]) {
          expect(rbRow.get(`[data-test="${testId}"]`).classes()).not.toContain('dashboard-panel__cell-strong')
        }
        // 差值语义色 / 警示 / 弱化
        expect(coreCell(rbRow, 'diff').classes()).toContain('diff-pos')
        expect(coreCell(positionRowOf(w, 'ag2601'), 'diff').classes()).toContain('diff-neg')
        const unknownRow = positionRowOf(w, 'cu2601')
        expect(coreCell(unknownRow, 'diff').classes()).toContain('position-diff-warning')
        expect(coreCell(unknownRow, 'accountNet').classes()).toContain('cell-muted')
        // 离线行弱化
        expect(positionRowOf(w, 'al2601').classes()).toContain('dashboard-row--offline')
        expect(rbRow.classes()).not.toContain('dashboard-row--offline')
        w.unmount()
      })

      it('核心 4 列自适应宽度（引擎公式 64–640）、文本容器 max-width = 宽 − 24、aria-valuenow 与 th/td 同源；title 口径保持', async () => {
        mockMatchedPosition()
        const w = await mountDashboard()
        const row = w.get('[data-test="position-row"]')
        const expectations: Record<CoreKey, { values: string[]; width: number }> = {
          instrument: { values: ['rb2601'], width: 88 },
          diff: { values: ['0'], width: 88 },
          accountNet: { values: ['+2'], width: 88 },
          strategyNet: { values: ['+2'], width: 88 },
        }
        for (const key of CORE_KEYS) {
          const expected = expectedCoreWidth(key, expectations[key]!.values)
          expect(expected).toBe(expectations[key]!.width)
          expect(headWidth(w, 'positions', key)).toBe(expected)
          const th = headOf(w, key)
          expect(th.text()).toBe(CORE_LABELS[CORE_KEYS.indexOf(key)])
          expect(th.attributes('title')).toBe(CORE_LABELS[CORE_KEYS.indexOf(key)])
          const td = coreCell(row, key)
          expect(cssOf(th).width).toBe(`${expected}px`)
          expect(cssOf(td).width).toBe(`${expected}px`)
          expect((th.get('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe(`${expected - 24}px`)
          expect((td.get('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe(`${expected - 24}px`)
          const resizer = w.get(`[data-test="dashboard-positions-resize-${key}"]`)
          expect(resizer.attributes('aria-valuenow')).toBe(String(expected))
        }
        // 未截断的合约列不给 td title（保留行级 title）
        expect(coreCell(row, 'instrument').attributes('title')).toBeUndefined()
        expect(row.attributes('title')).toBe('双击或按 Enter 打开下单板（预填平仓单）')
        // 差值列 title 恒为 row.diffTitle（匹配行）
        expect(coreCell(row, 'diff').attributes('title')).toBe('策略净仓与账户净仓匹配（持仓差值 0）')
        // 未截断的账户净仓 title 为空（空则不给）；策略净仓保留行模型既有 title
        expect(coreCell(row, 'accountNet').attributes('title')).toBeUndefined()
        expect(coreCell(row, 'strategyNet').attributes('title')).toBe('策略净仓（所有策略上报净手数之和，多正空负）')
        w.unmount()
      })

      it('核心列键盘覆盖：ArrowRight +16 / ArrowLeft 下限 64；覆盖持久化到用户页条 widths、不上行 put（不含 widths）', async () => {
        loginAs(7)
        seedPositionState(':7', {
          version: TABLE_COLUMN_STATE_VERSION,
          order: [...POSITION_COLUMN_KEYS],
          visible: ['account'],
          widths: {},
        })
        mockMatchedPosition()
        const w = await mountDashboard()
        await flushPromises()
        const row = w.get('[data-test="position-row"]')
        const expectedWidths: Record<CoreKey, number> = {
          instrument: 104,
          diff: 104,
          accountNet: 104,
          strategyNet: 104,
        }
        for (const key of CORE_KEYS) {
          const adaptive = headWidth(w, 'positions', key)
          expect(userPreferencesApi.put).not.toHaveBeenCalled()
          await w.get(`[data-test="dashboard-positions-resize-${key}"]`).trigger('keydown', { key: 'ArrowRight' })
          await flushPromises()
          const widened = adaptive + COLUMN_WIDTH_STEP
          expect(widened).toBe(expectedWidths[key])
          expect(headWidth(w, 'positions', key)).toBe(widened)
          expect(cssOf(coreCell(row, key)).width).toBe(`${widened}px`)
          expect(w.get(`[data-test="dashboard-positions-resize-${key}"]`).attributes('aria-valuenow'))
            .toBe(String(widened))
          expect(stateMap(':7')['dashboard:positions']!.widths).toMatchObject({ [key]: widened })
          expect(userPreferencesApi.put).not.toHaveBeenCalled()
        }
        expect(stateMap(':7')['dashboard:positions']!.widths).toEqual({
          instrument: 104, diff: 104, accountNet: 104, strategyNet: 104,
        })

        // ArrowLeft 收窄到覆盖下限 64（再按仍停在下限）
        for (let i = 0; i < 12; i += 1) {
          await w.get('[data-test="dashboard-positions-resize-diff"]').trigger('keydown', { key: 'ArrowLeft' })
        }
        await flushPromises()
        expect(COLUMN_WIDTH_OVERRIDE_MIN).toBe(64)
        expect(headWidth(w, 'positions', 'diff')).toBe(64)
        expect((stateMap(':7')['dashboard:positions']!.widths as Record<string, number>).diff).toBe(64)
        expect(userPreferencesApi.put).not.toHaveBeenCalled()
        // 第二列自身覆盖 64 不影响其冻结偏移（仍等于首列有效宽 104）
        expect(offsetOf(headOf(w, 'diff'))).toBe('104px')
        w.unmount()
      })

      it('预置核心列列宽超上限 1200：normalize 后渲染宽 / aria-valuenow 同步为 1200', async () => {
        seedPositionState('', {
          version: TABLE_COLUMN_STATE_VERSION,
          order: [...POSITION_COLUMN_KEYS],
          visible: ['account'],
          widths: { instrument: 5000, diff: 1200 },
        })
        mockMatchedPosition()
        const w = await mountDashboard()
        expect(COLUMN_WIDTH_OVERRIDE_MAX).toBe(1200)
        expect(headWidth(w, 'positions', 'instrument')).toBe(1200)
        expect(headWidth(w, 'positions', 'diff')).toBe(1200)
        expect(cssOf(headOf(w, 'instrument')).width).toBe('1200px')
        expect(w.get('[data-test="dashboard-positions-resize-instrument"]').attributes('aria-valuenow')).toBe('1200')
        expect(userPreferencesApi.put).not.toHaveBeenCalled()
        w.unmount()
      })

      it('覆盖优先且不随新数据变化；双击手柄恢复自适应按新数据重算，偏移变量跟随', async () => {
        mockMatchedPosition()
        const w = await mountDashboard()
        expect(headWidth(w, 'positions', 'instrument')).toBe(88)
        await w.get('[data-test="dashboard-positions-resize-instrument"]').trigger('keydown', { key: 'ArrowRight' })
        await flushPromises()
        expect(headWidth(w, 'positions', 'instrument')).toBe(104)
        expect(stateMap()['dashboard:positions']!.widths).toEqual({ instrument: 104 })

        const longInstrument = 'IF2601'.repeat(17)
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          position({ account_id: 'acc_a', instrument_id: longInstrument, direction: 'Long', volume: 2, seq: 10 }),
        ]))
        setAlertsPayload({
          positions: [
            alertsEntry({
              account_id: 'acc_a', instrument_id: longInstrument,
              actual_net: 2, strategy_net: 2, position_diff: 0, status: 'matched',
            }),
          ],
        })
        await useTdPositionsStore().resetAndReload()
        await flushPromises()
        await nextTick()
        // 覆盖优先：新数据自适应已到上限 640，但首列保持覆盖 104；第二列偏移跟随首列有效宽
        expect(headWidth(w, 'positions', 'instrument')).toBe(104)
        expect(offsetOf(headOf(w, 'diff'))).toBe('104px')
        expect(stateMap()['dashboard:positions']!.widths).toEqual({ instrument: 104 })

        // 双击手柄清覆盖 → 回到新数据自适应 640，偏移变量同步
        await w.get('[data-test="dashboard-positions-resize-instrument"]').trigger('dblclick')
        await flushPromises()
        expect(headWidth(w, 'positions', 'instrument')).toBe(640)
        expect(headWidth(w, 'positions', 'instrument'))
          .toBe(expectedCoreWidth('instrument', [longInstrument]))
        expect(offsetOf(headOf(w, 'diff'))).toBe('640px')
        expect(stateMap()['dashboard:positions']!.widths).toEqual({})
        expect(userPreferencesApi.put).not.toHaveBeenCalled()
        w.unmount()
      })

      it('「重置列宽」在只有核心列覆盖时可用：点击后核心列回自适应、widths 清空、order/visible 保留；核心列不进对话框 / order / visible', async () => {
        loginAs(7)
        mockMatchedPosition()
        const w = await mountDashboard()
        await flushPromises()
        await openSettings(w, 'positions')
        // 改一次显隐让 order/visible 落盘（PUT 一次，且不含 widths）；此后列宽操作不再上行
        await togglePositionColumnsInDialog(['longTotal'])
        await flushPromises()
        expect(userPreferencesApi.put).toHaveBeenCalledTimes(1)
        const [putKey, patch] = vi.mocked(userPreferencesApi.put).mock.calls[0] as [string, Record<string, unknown>]
        expect(putKey).toBe('table-column-state')
        expect(JSON.stringify(patch)).not.toContain('widths')
        vi.mocked(userPreferencesApi.put).mockClear()
        // 初始无覆盖：重置列宽按钮禁用
        expect(bodyDom().get('[data-test="td-column-reset-widths"]').attributes('disabled')).toBeDefined()
        // 核心列不进对话框 / 不可隐藏 / 不可调整列顺序
        expect(dialogColumnKeys()).toEqual([...POSITION_COLUMN_KEYS])
        for (const key of CORE_KEYS) {
          expect(dialogColumnKeys()).not.toContain(key)
          expect(bodyDom().find(`[data-test="td-column-visible-${key}"]`).exists()).toBe(false)
          expect(bodyDom().find(`[data-test="td-column-up-${key}"]`).exists()).toBe(false)
          expect(bodyDom().find(`[data-test="td-column-down-${key}"]`).exists()).toBe(false)
        }
        await closeSettings()

        // 仅核心列（差值）覆盖：键盘 ArrowRight
        expect(headWidth(w, 'positions', 'diff')).toBe(88)
        await w.get('[data-test="dashboard-positions-resize-diff"]').trigger('keydown', { key: 'ArrowRight' })
        await flushPromises()
        expect(headWidth(w, 'positions', 'diff')).toBe(104)
        expect(stateMap(':7')['dashboard:positions']!.widths).toEqual({ diff: 104 })
        expect(userPreferencesApi.put).not.toHaveBeenCalled()

        // 只有核心列覆盖时「重置列宽」可用；点击清空核心覆盖
        await openSettings(w, 'positions')
        const resetButton = bodyDom().get('[data-test="td-column-reset-widths"]')
        expect(resetButton.attributes('disabled')).toBeUndefined()
        await resetButton.trigger('click')
        await flushPromises()
        expect(headWidth(w, 'positions', 'diff')).toBe(88)
        expect(stateMap(':7')['dashboard:positions']!.widths).toEqual({})
        // 顺序 / 显隐保留；核心列 key 始终不在 order / visible
        expect(headKeys(w, 'positions')).toEqual(['account', 'longTotal'])
        expect(dialogColumnKeys()).toEqual([...POSITION_COLUMN_KEYS])
        const persisted = stateMap(':7')['dashboard:positions']!
        expect(persisted.order).toEqual([...POSITION_COLUMN_KEYS])
        expect(persisted.visible).toEqual(['account', 'longTotal'])
        for (const key of CORE_KEYS) {
          expect(persisted.order).not.toContain(key)
          expect(persisted.visible).not.toContain(key)
        }
        expect(userPreferencesApi.put).not.toHaveBeenCalled()
        await closeSettings()
        w.unmount()
      })

      it('远端 hydrate 保留本地核心列宽度覆盖：只应用远端 order / visible，widths 与核心列渲染宽不变', async () => {
        loginAs(7)
        seedPositionState(':7', {
          version: TABLE_COLUMN_STATE_VERSION,
          order: [...POSITION_COLUMN_KEYS],
          visible: ['account'],
          widths: { instrument: 200 },
        })
        const remoteOrder = [
          'longTotal', 'account',
          ...POSITION_COLUMN_KEYS.filter(key => key !== 'longTotal' && key !== 'account'),
        ]
        mockRemote({
          'dashboard:positions': {
            version: TABLE_COLUMN_STATE_VERSION,
            order: remoteOrder,
            visible: ['account'],
          },
        })
        mockMatchedPosition()
        const w = await mountDashboard()
        await flushPromises()
        await nextTick()
        expect(headWidth(w, 'positions', 'instrument')).toBe(200)
        expect(offsetOf(headOf(w, 'diff'))).toBe('200px')
        const persisted = stateMap(':7')['dashboard:positions']!
        expect(persisted.widths).toEqual({ instrument: 200 })
        expect(persisted.order).toEqual(remoteOrder)
        expect(persisted.visible).toEqual(['account'])
        for (const key of CORE_KEYS) {
          expect(persisted.order).not.toContain(key)
          expect(persisted.visible).not.toContain(key)
        }
        expect(headKeys(w, 'positions')).toEqual(['account'])
        expect(userPreferencesApi.put).not.toHaveBeenCalled()
        w.unmount()
      })

      it('核心列窄覆盖截断时 title 给全文（账户净仓 / 策略净仓）；未截断的合约列无 title、差值列仍用 row.diffTitle', async () => {
        seedPositionState('', {
          version: TABLE_COLUMN_STATE_VERSION,
          order: [...POSITION_COLUMN_KEYS],
          visible: ['account'],
          widths: { accountNet: 64, strategyNet: 64 },
        })
        const big = 123456789012345
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          position({ account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Long', volume: big, seq: 10 }),
        ]))
        setAlertsPayload({
          positions: [
            alertsEntry({
              account_id: 'acc_a', instrument_id: 'rb2601',
              actual_net: big, strategy_net: big, position_diff: 0, status: 'matched',
            }),
          ],
        })
        const w = await mountDashboard()
        const row = w.get('[data-test="position-row"]')
        const netCell = coreCell(row, 'accountNet')
        expect(netCell.text().startsWith('+')).toBe(true)
        expect(netCell.attributes('title')).toBe(netCell.text())
        const strategyCell = coreCell(row, 'strategyNet')
        expect(strategyCell.text()).toBe(netCell.text())
        expect(strategyCell.attributes('title')).toBe(strategyCell.text())
        expect(coreCell(row, 'diff').attributes('title')).toBe('策略净仓与账户净仓匹配（持仓差值 0）')
        expect(coreCell(row, 'instrument').attributes('title')).toBeUndefined()
        w.unmount()
      })

      it('截图场景回归（#1275）：持仓 5 个可见列按内容公式定宽、旧下限消失、冻结偏移与 max-width 同源', async () => {
        // 非 admin：默认可见 5 列 = 合约代码 / 持仓差值 / 账户净仓 / 策略净仓 / 账户
        useAuthStore().user!.role = 'user'
        mockMatchedPosition()
        const w = await mountDashboard()
        const row = w.get('[data-test="position-row"]')
        const keys = ['instrument', 'diff', 'accountNet', 'strategyNet', 'account'] as const
        // #1369：4 核心列表头各 +12 排序按钮预留（76 → 88）；账户列仍由值宽 40 主导（64）
        const expected = [88, 88, 88, 88, 64]
        expect(w.get('.dashboard-panel--position thead tr').findAll('th')).toHaveLength(5)

        const widths = keys.map(key => headWidth(w, 'positions', key))
        expect(widths).toEqual(expected)
        // 4 × 88 + 64 = 416（旧值 4 × 76 + 64 = 368；账户名场景 482 = 416 + 66 与 per-column 值一致）
        expect(widths.reduce((sum, width) => sum + width, 0)).toBe(416)
        // 不再出现旧的类型基线渲染下限 134 / 120 / 120 / 120 / 134
        expect(widths).not.toEqual([134, 120, 120, 120, 134])

        for (const [index, key] of keys.entries()) {
          const width = expected[index]!
          const th = w.get(`[data-test="dashboard-positions-head-${key}"]`)
          const td = key === 'account' ? cell(row, 'positions', 'account') : coreCell(row, key)
          expect(cssOf(th).width).toBe(`${width}px`)
          expect(cssOf(td).width).toBe(`${width}px`)
          expect((th.get('.ds-table__cell-text').element as HTMLElement).style.maxWidth)
            .toBe(`${width - 24}px`)
          expect((td.get('.ds-table__cell-text').element as HTMLElement).style.maxWidth)
            .toBe(`${width - 24}px`)
        }
        // 固定核心列冻结偏移跟随首列新宽度（不写死旧下限 134px）
        expect(offsetOf(headOf(w, 'instrument'))).toBe('0px')
        expect(offsetOf(headOf(w, 'diff'))).toBe('88px')
        expect(offsetOf(coreCell(row, 'instrument'))).toBe('0px')
        expect(offsetOf(coreCell(row, 'diff'))).toBe('88px')
        w.unmount()

        // 账户展示名 simnow模拟-ocm：账户列 106 + 24 = 130，5 列合计 482
        vi.mocked(tdApi.listAccounts).mockResolvedValue({
          available: true,
          accounts: [{
            account_id: 'acc_a', account_name: 'simnow模拟-ocm', gateway: 'dztd_ctp', enabled: true,
          }],
        })
        mockMatchedPosition()
        const w2 = await mountDashboard()
        const namedRow = w2.get('[data-test="position-row"]')
        const namedWidths = keys.map(key => headWidth(w2, 'positions', key))
        expect(namedWidths).toEqual([88, 88, 88, 88, 130])
        expect(namedWidths.reduce((sum, width) => sum + width, 0)).toBe(482)
        expect(cell(namedRow, 'positions', 'account').text()).toBe('simnow模拟-ocm')
        expect(offsetOf(headOf(w2, 'diff'))).toBe('88px')
        w2.unmount()
      })
    })

    // ===== #1369：仪表盘持仓 / 资金表行排序（共享 useTableRowSort + SortableColumnHeader）=====
    describe('#1369 仪表盘持仓 / 资金表行排序', () => {
      /** 行排序本地存储键（字面值，独立于实现常量；匿名无后缀 / 登录用户带 `:<user_id>`） */
      const ROW_SORT_STORAGE_KEY = 'dztrader:table-row-sort:v1'
      const POSITION_ALL_KEYS = [
        'instrument', 'diff', 'accountNet', 'strategyNet', ...POSITION_COLUMN_KEYS,
      ]
      const FUNDS_ALL_KEYS = ['fundAccount', ...FUNDS_KEYS]

      function positionRowEls(wrapper: DashboardWrapper): RowWrapper[] {
        return wrapper.findAll('.dashboard-panel--position [data-test="position-row"]')
      }

      /** 持仓行 key 序列：`account_id|instrument_id`（DOM 顺序；首列为合约代码） */
      function positionRowKeys(wrapper: DashboardWrapper): string[] {
        return positionRowEls(wrapper).map(
          row => `${row.attributes('data-account-id')}|${row.findAll('td')[0]!.text()}`,
        )
      }

      /** 资金行 key 序列：`account_id`（DOM 顺序） */
      function fundRowKeys(wrapper: DashboardWrapper): string[] {
        return wrapper.findAll('[data-test="fund-row"]')
          .map(row => row.attributes('data-account-id') ?? '')
      }

      function sortButton(
        wrapper: DashboardWrapper,
        panel: 'positions' | 'funds',
        key: string,
      ): RowWrapper {
        return wrapper.get(`[data-test="dashboard-${panel}-sort-${key}"]`)
      }

      function sortIndicator(
        wrapper: DashboardWrapper,
        panel: 'positions' | 'funds',
        key: string,
      ): string {
        return sortButton(wrapper, panel, key).get('.ds-sort-header__indicator').text()
      }

      function ariaSort(
        wrapper: DashboardWrapper,
        panel: 'positions' | 'funds',
        key: string,
      ): string | undefined {
        return wrapper.get(`[data-test="dashboard-${panel}-head-${key}"]`).attributes('aria-sort')
      }

      async function clickSort(
        wrapper: DashboardWrapper,
        panel: 'positions' | 'funds',
        key: string,
      ): Promise<void> {
        await sortButton(wrapper, panel, key).trigger('click')
        await nextTick()
      }

      const rowSortStorage = (suffix = ''): Record<string, unknown> =>
        JSON.parse(localStorage.getItem(`${ROW_SORT_STORAGE_KEY}${suffix}`) ?? '{}')

      /** 资金行登录态注入（进度 + 可选细状态）：与资金面板同一份 tdAccounts 行镜像 */
      function applyFundLogin(
        accountId: string,
        progress: { min: number; max: number; current: number },
        state: TdState = 'Ready',
      ): void {
        useProgressStore().applyProgress(accountId, progress)
        useTdAccountsStore().applyTdStatus(accountId, {
          account_id: accountId,
          state,
          date: '',
          login_time: '',
          progress_desc: '',
          progress_min: progress.min,
          progress_max: progress.max,
          progress_current: progress.current,
          settlement_unconfirmed: false,
          last_error: null,
          ext: {},
        })
      }

      function mockAccounts(
        ids: readonly string[],
        names: Record<string, string> = {},
      ): void {
        vi.mocked(tdApi.listAccounts).mockResolvedValue({
          available: true,
          accounts: ids.map(accountId => ({
            account_id: accountId,
            account_name: names[accountId] ?? '',
            gateway: 'dztd_ctp',
            enabled: true,
          })),
        })
      }

      it('所有可排数据列（核心 + 可调，含默认隐藏的多空列）都有原生 button.ds-sort-header 入口且初始 aria-sort=none / 指示器为空；操作列无入口无 aria-sort', async () => {
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          position({ account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Long', volume: 2, seq: 10 }),
        ]))
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
          account({ account_id: 'acc_a' }),
        ]))
        const w = await mountDashboard()
        // 持仓展开 12 个默认隐藏的多空列 → 13 个可调列 + 4 个核心列全部渲染
        await openSettings(w, 'positions')
        await togglePositionColumnsInDialog(POSITION_DETAIL_KEYS)
        await closeSettings()
        expect(allHeadKeys(w, 'positions')).toEqual(POSITION_ALL_KEYS)
        for (const key of POSITION_ALL_KEYS) {
          const th = w.get(`[data-test="dashboard-positions-head-${key}"]`)
          expect(th.attributes('aria-sort'), `positions/${key} aria-sort`).toBe('none')
          const button = sortButton(w, 'positions', key)
          expect(button.element.tagName, `positions/${key} 原生 button`).toBe('BUTTON')
          expect(button.classes(), `positions/${key} 排序按钮类`).toContain('ds-sort-header')
          expect(button.attributes('type'), `positions/${key} type`).toBe('button')
          expect(button.attributes('title'), `positions/${key} title`).toBe('点击排序：升序 → 降序 → 默认')
          expect(button.attributes('data-test'), `positions/${key} data-test`)
            .toBe(`dashboard-positions-sort-${key}`)
          expect(button.get('.ds-sort-header__indicator').text(), `positions/${key} 指示器初始为空`).toBe('')
          // 排序按钮与列宽手柄同级（都是 th 的直接子节点），手柄不嵌在按钮里
          expect(button.element.parentElement, `positions/${key} 按钮挂在 th 上`).toBe(th.element)
          expect(button.find('.ds-col-resizer').exists()).toBe(false)
          const resizer = th.get(`[data-test="dashboard-positions-resize-${key}"]`)
          expect(resizer.element.parentElement, `positions/${key} 手柄挂在 th 上`).toBe(th.element)
        }
        // 管理员「操作」列不可排：无排序按钮、无 aria-sort
        const opTh = w.get('.dashboard-panel--position thead th.dashboard-panel__op-col')
        expect(opTh.attributes('aria-sort')).toBeUndefined()
        expect(opTh.find('.ds-sort-header').exists()).toBe(false)
        expect(opTh.findAll('button, input')).toHaveLength(0)

        expect(allHeadKeys(w, 'funds')).toEqual(FUNDS_ALL_KEYS)
        for (const key of FUNDS_ALL_KEYS) {
          const th = w.get(`[data-test="dashboard-funds-head-${key}"]`)
          expect(th.attributes('aria-sort'), `funds/${key} aria-sort`).toBe('none')
          const button = sortButton(w, 'funds', key)
          expect(button.element.tagName, `funds/${key} 原生 button`).toBe('BUTTON')
          expect(button.classes(), `funds/${key} 排序按钮类`).toContain('ds-sort-header')
          expect(button.attributes('type'), `funds/${key} type`).toBe('button')
          expect(button.attributes('title'), `funds/${key} title`).toBe('点击排序：升序 → 降序 → 默认')
          expect(button.attributes('data-test'), `funds/${key} data-test`)
            .toBe(`dashboard-funds-sort-${key}`)
          expect(button.get('.ds-sort-header__indicator').text(), `funds/${key} 指示器初始为空`).toBe('')
          expect(button.element.parentElement, `funds/${key} 按钮挂在 th 上`).toBe(th.element)
          expect(button.find('.ds-col-resizer').exists()).toBe(false)
          const resizer = th.get(`[data-test="dashboard-funds-resize-${key}"]`)
          expect(resizer.element.parentElement, `funds/${key} 手柄挂在 th 上`).toBe(th.element)
        }
        // 资金表无操作列：所有表头都是可排数据列
        expect(w.findAll('.dashboard-panel--fund thead th')).toHaveLength(FUNDS_ALL_KEYS.length)
        w.unmount()
      })

      it('三态循环：升序 → 降序 → 取消回默认；点另一列从升序开始且前一列 aria-sort 回 none', async () => {
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          position({ account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Long', volume: 2, seq: 10 }),
          position({ account_id: 'acc_a', instrument_id: 'ag2601', direction: 'Long', volume: 5, seq: 11 }),
        ]))
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
          account({ account_id: 'acc_a', balance: 100 }),
          account({ account_id: 'acc_b', balance: 300 }),
          account({ account_id: 'acc_c', balance: 200 }),
        ]))
        const w = await mountDashboard()

        // 资金：默认 account_id 升序
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_b', 'acc_c'])
        expect(ariaSort(w, 'funds', 'balance')).toBe('none')
        expect(sortIndicator(w, 'funds', 'balance')).toBe('')
        await clickSort(w, 'funds', 'balance')
        expect(ariaSort(w, 'funds', 'balance')).toBe('ascending')
        expect(sortIndicator(w, 'funds', 'balance')).toBe('▲')
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_c', 'acc_b'])
        expect(ariaSort(w, 'funds', 'fundAccount')).toBe('none')
        expect(ariaSort(w, 'funds', 'status')).toBe('none')
        await clickSort(w, 'funds', 'balance')
        expect(ariaSort(w, 'funds', 'balance')).toBe('descending')
        expect(sortIndicator(w, 'funds', 'balance')).toBe('▼')
        expect(fundRowKeys(w)).toEqual(['acc_b', 'acc_c', 'acc_a'])
        await clickSort(w, 'funds', 'balance')
        expect(ariaSort(w, 'funds', 'balance')).toBe('none')
        expect(sortIndicator(w, 'funds', 'balance')).toBe('')
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_b', 'acc_c'])
        // 点另一列（fundAccount）从升序开始；前一列（balance）回 none / 指示器空
        await clickSort(w, 'funds', 'balance')
        await clickSort(w, 'funds', 'fundAccount')
        expect(ariaSort(w, 'funds', 'balance')).toBe('none')
        expect(sortIndicator(w, 'funds', 'balance')).toBe('')
        expect(ariaSort(w, 'funds', 'fundAccount')).toBe('ascending')
        expect(sortIndicator(w, 'funds', 'fundAccount')).toBe('▲')
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_b', 'acc_c'])
        await clickSort(w, 'funds', 'fundAccount')
        expect(fundRowKeys(w)).toEqual(['acc_c', 'acc_b', 'acc_a'])
        await clickSort(w, 'funds', 'fundAccount')
        expect(ariaSort(w, 'funds', 'fundAccount')).toBe('none')
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_b', 'acc_c'])

        // 持仓：默认 (account, instrument) 升序 [ag, rb]；按 accountNet 升序 [rb(2), ag(5)]
        expect(positionRowKeys(w)).toEqual(['acc_a|ag2601', 'acc_a|rb2601'])
        await clickSort(w, 'positions', 'accountNet')
        expect(ariaSort(w, 'positions', 'accountNet')).toBe('ascending')
        expect(sortIndicator(w, 'positions', 'accountNet')).toBe('▲')
        expect(positionRowKeys(w)).toEqual(['acc_a|rb2601', 'acc_a|ag2601'])
        await clickSort(w, 'positions', 'accountNet')
        expect(ariaSort(w, 'positions', 'accountNet')).toBe('descending')
        expect(sortIndicator(w, 'positions', 'accountNet')).toBe('▼')
        expect(positionRowKeys(w)).toEqual(['acc_a|ag2601', 'acc_a|rb2601'])
        await clickSort(w, 'positions', 'accountNet')
        expect(ariaSort(w, 'positions', 'accountNet')).toBe('none')
        expect(sortIndicator(w, 'positions', 'accountNet')).toBe('')
        expect(positionRowKeys(w)).toEqual(['acc_a|ag2601', 'acc_a|rb2601'])
        w.unmount()
      })

      it('点击区与列宽手柄分离：点排序按钮不改列宽 / 不启动拖拽；手柄 mousedown / click 不改排序状态', async () => {
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          position({ account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Long', volume: 2, seq: 10 }),
          position({ account_id: 'acc_a', instrument_id: 'ag2601', direction: 'Long', volume: 5, seq: 11 }),
        ]))
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
          account({ account_id: 'acc_a', balance: 100 }),
          account({ account_id: 'acc_b', balance: 300 }),
          account({ account_id: 'acc_c', balance: 200 }),
        ]))
        const w = await mountDashboard()

        const fundWidth = headWidth(w, 'funds', 'balance')
        await clickSort(w, 'funds', 'balance')
        expect(headWidth(w, 'funds', 'balance')).toBe(fundWidth)
        // 点排序按钮没有启动拖拽会话：此后移动鼠标不会改宽
        window.dispatchEvent(new MouseEvent('mousemove', { clientX: 500 }))
        await nextTick()
        expect(headWidth(w, 'funds', 'balance')).toBe(fundWidth)
        expect(stateMap()['dashboard:funds']).toBeUndefined()
        expect(ariaSort(w, 'funds', 'balance')).toBe('ascending')
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_c', 'acc_b'])

        const fundResizer = w.get('[data-test="dashboard-funds-resize-balance"]')
        // 手柄 click：不改排序状态
        await fundResizer.trigger('click')
        await nextTick()
        expect(ariaSort(w, 'funds', 'balance')).toBe('ascending')
        expect(sortIndicator(w, 'funds', 'balance')).toBe('▲')
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_c', 'acc_b'])
        // 手柄 mousedown 开始拖拽（改宽），排序状态保持
        fundResizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
        window.dispatchEvent(new MouseEvent('mousemove', { clientX: 140 }))
        await nextTick()
        expect(headWidth(w, 'funds', 'balance')).toBe(fundWidth + 40)
        window.dispatchEvent(new MouseEvent('mouseup'))
        await nextTick()
        expect(ariaSort(w, 'funds', 'balance')).toBe('ascending')
        expect(sortIndicator(w, 'funds', 'balance')).toBe('▲')
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_c', 'acc_b'])

        // 持仓核心列同理：点排序按钮不改宽；手柄 mousedown / click 不改排序
        const posWidth = headWidth(w, 'positions', 'diff')
        await clickSort(w, 'positions', 'diff')
        expect(headWidth(w, 'positions', 'diff')).toBe(posWidth)
        expect(ariaSort(w, 'positions', 'diff')).toBe('ascending')
        const posResizer = w.get('[data-test="dashboard-positions-resize-diff"]')
        await posResizer.trigger('click')
        await nextTick()
        expect(ariaSort(w, 'positions', 'diff')).toBe('ascending')
        posResizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 50, button: 0, bubbles: true }))
        window.dispatchEvent(new MouseEvent('mousemove', { clientX: 60 }))
        await nextTick()
        // 拖拽改了列宽但排序方向 / 指示器不变
        expect(ariaSort(w, 'positions', 'diff')).toBe('ascending')
        expect(sortIndicator(w, 'positions', 'diff')).toBe('▲')
        window.dispatchEvent(new MouseEvent('mouseup'))
        await nextTick()
        w.unmount()
      })

      it('排序只改行序：列顺序 / 显隐 / 列宽与列状态存储完全不变；固定核心列仍不在列设置里', async () => {
        localStorage.setItem(TABLE_COLUMN_STATE_STORAGE_KEY, JSON.stringify({
          'dashboard:positions': {
            version: TABLE_COLUMN_STATE_VERSION,
            order: [...POSITION_COLUMN_KEYS],
            visible: ['account'],
            widths: { instrument: 200 },
          },
          'dashboard:funds': {
            version: TABLE_COLUMN_STATE_VERSION,
            order: [...FUNDS_KEYS],
            visible: [...FUNDS_KEYS],
            widths: { balance: 180 },
          },
        }))
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          position({ account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Long', volume: 2, seq: 10 }),
          position({ account_id: 'acc_b', instrument_id: 'ag2601', direction: 'Long', volume: 5, seq: 11 }),
        ]))
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
          account({ account_id: 'acc_a', balance: 100 }),
          account({ account_id: 'acc_b', balance: 300 }),
        ]))
        // 差值：rb=+2 / ag=-4（升序 ag 在前）；差值为可排序键，避免全空值退到 tie-break
        setAlertsPayload({
          positions: [
            alertsEntry({
              account_id: 'acc_a', instrument_id: 'rb2601',
              actual_net: 2, strategy_net: 4, position_diff: 2, status: 'mismatched',
            }),
            alertsEntry({
              account_id: 'acc_b', instrument_id: 'ag2601',
              actual_net: 5, strategy_net: 1, position_diff: -4, status: 'mismatched',
            }),
          ],
        })
        const w = await mountDashboard()

        const styleSnapshot = (panel: 'positions' | 'funds'): string[] => {
          const panelClass = panel === 'positions' ? 'position' : 'fund'
          return w.findAll(`.dashboard-panel--${panelClass} thead th`)
            .map(th => (th.element as HTMLElement).style.width)
        }
        const positionsOrderBefore = allHeadKeys(w, 'positions')
        const fundsOrderBefore = allHeadKeys(w, 'funds')
        const positionsWidthsBefore = styleSnapshot('positions')
        const fundsWidthsBefore = styleSnapshot('funds')
        const columnStateBefore = localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)
        // 固定核心列仍不在列设置里（预置状态只含可调列）
        expect(positionsOrderBefore).toEqual([
          'instrument', 'diff', 'accountNet', 'strategyNet', 'account',
        ])
        expect(headWidth(w, 'positions', 'instrument')).toBe(200)
        expect(headWidth(w, 'funds', 'balance')).toBe(180)
        expect(w.find('[data-test="dashboard-positions-head-longTotal"]').exists()).toBe(false)

        // 三项排序都改变行序
        await clickSort(w, 'positions', 'instrument')
        await clickSort(w, 'positions', 'diff')
        await clickSort(w, 'funds', 'balance')
        await clickSort(w, 'funds', 'balance') // 降序
        expect(ariaSort(w, 'positions', 'diff')).toBe('ascending')
        expect(ariaSort(w, 'funds', 'balance')).toBe('descending')
        expect(positionRowKeys(w)).toEqual(['acc_b|ag2601', 'acc_a|rb2601'])
        expect(fundRowKeys(w)).toEqual(['acc_b', 'acc_a'])

        // 列顺序 / 显隐 / 列宽 / 列状态存储完全不变
        expect(allHeadKeys(w, 'positions')).toEqual(positionsOrderBefore)
        expect(allHeadKeys(w, 'funds')).toEqual(fundsOrderBefore)
        expect(styleSnapshot('positions')).toEqual(positionsWidthsBefore)
        expect(styleSnapshot('funds')).toEqual(fundsWidthsBefore)
        expect(localStorage.getItem(TABLE_COLUMN_STATE_STORAGE_KEY)).toBe(columnStateBefore)
        expect(w.find('[data-test="dashboard-positions-head-longTotal"]').exists()).toBe(false)
        // 对话框顺序不变，固定核心列仍不进对话框
        await openSettings(w, 'positions')
        expect(dialogColumnKeys()).toEqual([...POSITION_COLUMN_KEYS])
        for (const key of ['instrument', 'diff', 'accountNet', 'strategyNet', 'action']) {
          expect(dialogColumnKeys()).not.toContain(key)
        }
        await closeSettings()
        await openSettings(w, 'funds')
        expect(dialogColumnKeys()).toEqual([...FUNDS_KEYS])
        expect(dialogColumnKeys()).not.toContain('fundAccount')
        await closeSettings()
        w.unmount()
      })

      it('数值按数值排序（不是显示字符串）；空值 / 占位按空值升序最前、降序最后', async () => {
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
          account({ account_id: 'acc_a', balance: 1000 }),
          account({ account_id: 'acc_b', balance: 900 }),
          emptyAccount({ account_id: 'acc_c' }),
        ]))
        const w = await mountDashboard()
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_b', 'acc_c'])
        // 显示文本：'1,000.00' vs '900.00'（字符串序会把 1,000 排在 900 前）；按数值 900 < 1000
        expect(cell(fundRow(w, 'acc_a'), 'funds', 'balance').text()).toBe('1,000.00')
        expect(cell(fundRow(w, 'acc_b'), 'funds', 'balance').text()).toBe('900.00')
        expect(cell(fundRow(w, 'acc_c'), 'funds', 'balance').text()).toBe('—')
        await clickSort(w, 'funds', 'balance')
        expect(ariaSort(w, 'funds', 'balance')).toBe('ascending')
        // 占位行（has_data:false）按空值最前，数值 900 < 1000
        expect(fundRowKeys(w)).toEqual(['acc_c', 'acc_b', 'acc_a'])
        await clickSort(w, 'funds', 'balance')
        expect(ariaSort(w, 'funds', 'balance')).toBe('descending')
        // 空值降序最后
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_b', 'acc_c'])
        w.unmount()
      })

      it('资金数值列逐列映射与出入金文本（与显示同源）；切列从升序开始', async () => {
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
          account({
            account_id: 'acc_a', balance: 100, available: 300, frozen: 200, margin: 100,
            commission: 300, withdraw_quota: 200, deposit: 50_000, withdraw: 1234.5,
          }),
          account({
            account_id: 'acc_b', balance: 200, available: 100, frozen: 300, margin: 300,
            commission: 200, withdraw_quota: 100, deposit: 900, withdraw: 0,
          }),
          account({
            account_id: 'acc_c', balance: 300, available: 200, frozen: 100, margin: 200,
            commission: 100, withdraw_quota: 300, deposit: 1000, withdraw: 2000,
          }),
        ]))
        const w = await mountDashboard()
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_b', 'acc_c'])
        const cases = [
          { key: 'balance', asc: ['acc_a', 'acc_b', 'acc_c'] },
          { key: 'available', asc: ['acc_b', 'acc_c', 'acc_a'] },
          { key: 'frozen', asc: ['acc_c', 'acc_a', 'acc_b'] },
          { key: 'margin', asc: ['acc_a', 'acc_c', 'acc_b'] },
          { key: 'commission', asc: ['acc_c', 'acc_b', 'acc_a'] },
          { key: 'withdraw', asc: ['acc_b', 'acc_a', 'acc_c'] },
        ] as const
        for (const { key, asc } of cases) {
          await clickSort(w, 'funds', key)
          expect(ariaSort(w, 'funds', key), `${key} aria-sort`).toBe('ascending')
          expect(sortIndicator(w, 'funds', key), `${key} indicator`).toBe('▲')
          expect(fundRowKeys(w), `${key} asc`).toEqual([...asc])
        }
        // 出入金文本排序：'入 +1,000.00...' < '入 +50,000.00...' < '入 +900.00...'
        expect(cell(fundRow(w, 'acc_a'), 'funds', 'flow').text())
          .toBe('入 +50,000.00 / 出 -1,234.50')
        await clickSort(w, 'funds', 'flow')
        expect(ariaSort(w, 'funds', 'withdraw')).toBe('none')
        expect(ariaSort(w, 'funds', 'flow')).toBe('ascending')
        expect(fundRowKeys(w)).toEqual(['acc_c', 'acc_a', 'acc_b'])
        w.unmount()
      })

      it('持仓核心数值列语义：账户净仓 / 差值 / 策略净仓（未知方向与未知状态按空值）', async () => {
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          position({ account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Long', volume: 5, seq: 10 }),
          position({ account_id: 'acc_a', instrument_id: 'ag2601', direction: 'Long', volume: 2, seq: 11 }),
          position({ account_id: 'acc_a', instrument_id: 'cu2601', direction: 'Unknown', volume: 4, seq: 12 }),
        ]))
        setAlertsPayload({
          positions: [
            alertsEntry({
              account_id: 'acc_a', instrument_id: 'rb2601', actual_net: 5, strategy_net: 3,
              position_diff: 1, status: 'mismatched',
            }),
            alertsEntry({
              account_id: 'acc_a', instrument_id: 'ag2601', actual_net: 2, strategy_net: 4,
              position_diff: 5, status: 'mismatched',
            }),
            alertsEntry({
              account_id: 'acc_a', instrument_id: 'cu2601', actual_net: null, strategy_net: 9,
              position_diff: null, status: 'unknown',
            }),
          ],
        })
        const w = await mountDashboard()
        const defaultOrder = ['acc_a|ag2601', 'acc_a|cu2601', 'acc_a|rb2601']
        expect(positionRowKeys(w)).toEqual(defaultOrder)
        // 未知方向行显示「未知」/「—」，排序按空值
        const cuRow = positionRowEls(w).find(row => row.findAll('td')[0]!.text() === 'cu2601')!
        expect(cuRow.get('[data-test="position-row-net"]').text()).toBe('未知')
        expect(cuRow.get('[data-test="position-row-diff"]').text()).toBe('—')
        expect(cuRow.get('[data-test="position-row-strategy-net"]').text()).toBe('—')
        const cases = [
          {
            key: 'accountNet',
            asc: ['acc_a|cu2601', 'acc_a|ag2601', 'acc_a|rb2601'],
            desc: ['acc_a|rb2601', 'acc_a|ag2601', 'acc_a|cu2601'],
          },
          {
            // 差值：rb=1 / ag=5，未知方向 cu 按空值
            key: 'diff',
            asc: ['acc_a|cu2601', 'acc_a|rb2601', 'acc_a|ag2601'],
            desc: ['acc_a|ag2601', 'acc_a|rb2601', 'acc_a|cu2601'],
          },
          {
            // 策略净仓：ag=4 / rb=3；status=unknown 的 cu 按空值（strategy_net=9 不参与）
            key: 'strategyNet',
            asc: ['acc_a|cu2601', 'acc_a|rb2601', 'acc_a|ag2601'],
            desc: ['acc_a|ag2601', 'acc_a|rb2601', 'acc_a|cu2601'],
          },
        ] as const
        for (const { key, asc, desc } of cases) {
          await clickSort(w, 'positions', key)
          expect(ariaSort(w, 'positions', key), `${key} asc aria`).toBe('ascending')
          expect(positionRowKeys(w), `${key} asc`).toEqual([...asc])
          await clickSort(w, 'positions', key)
          expect(ariaSort(w, 'positions', key), `${key} desc aria`).toBe('descending')
          expect(positionRowKeys(w), `${key} desc`).toEqual([...desc])
          await clickSort(w, 'positions', key)
          expect(positionRowKeys(w), `${key} cancel`).toEqual(defaultOrder)
        }
        w.unmount()
      })

      it('持仓 12 个多空列数值语义（合成行与缺失方向按空值）', async () => {
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          // R = acc_a|rb2601：多 5 / 空 2
          position({
            account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Long',
            volume: 5, today_volume: 1, yd_volume: 4, frozen_volume: 0,
            open_price: 3500, price: 3700, price_decimals: 0, seq: 10,
          }),
          position({
            account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Short',
            volume: 2, today_volume: 2, yd_volume: 0, frozen_volume: 1,
            open_price: 3300, price: 3800, price_decimals: 0, seq: 11,
          }),
          // A = acc_b|ag2601：多 2 / 空 6
          position({
            account_id: 'acc_b', instrument_id: 'ag2601', direction: 'Long',
            volume: 2, today_volume: 3, yd_volume: 1, frozen_volume: 2,
            open_price: 3600, price: 3400, price_decimals: 0, seq: 12,
          }),
          position({
            account_id: 'acc_b', instrument_id: 'ag2601', direction: 'Short',
            volume: 6, today_volume: 1, yd_volume: 5, frozen_volume: 0,
            open_price: 3200, price: 3900, price_decimals: 0, seq: 13,
          }),
        ]))
        setAlertsPayload({
          // C = acc_c|cu2601：合成行（group=null → 12 个多空列全部空值）
          positions: [
            alertsEntry({
              account_id: 'acc_c', instrument_id: 'cu2601',
              actual_net: 0, strategy_net: 0, position_diff: 0, status: 'matched',
            }),
          ],
        })
        const w = await mountDashboard()
        await openSettings(w, 'positions')
        await togglePositionColumnsInDialog(POSITION_DETAIL_KEYS)
        await closeSettings()
        const defaultOrder = [
          'acc_a|rb2601', 'acc_b|ag2601', 'acc_c|cu2601',
        ]
        expect(positionRowKeys(w)).toEqual(defaultOrder)
        // 每列：升序 = [空值合成行 C, ...非空行数值升序]；降序 = 反向且空值最后
        const detailExpected: Record<string, readonly [string, string]> = {
          longTotal: ['acc_b|ag2601', 'acc_a|rb2601'], // A:2 < R:5
          longToday: ['acc_a|rb2601', 'acc_b|ag2601'], // R:1 < A:3
          longYesterday: ['acc_b|ag2601', 'acc_a|rb2601'], // A:1 < R:4
          longFrozen: ['acc_a|rb2601', 'acc_b|ag2601'], // R:0 < A:2
          longOpenPrice: ['acc_a|rb2601', 'acc_b|ag2601'], // R:3500 < A:3600
          longPrice: ['acc_b|ag2601', 'acc_a|rb2601'], // A:3400 < R:3700
          shortTotal: ['acc_a|rb2601', 'acc_b|ag2601'], // R:2 < A:6
          shortToday: ['acc_b|ag2601', 'acc_a|rb2601'], // A:1 < R:2
          shortYesterday: ['acc_a|rb2601', 'acc_b|ag2601'], // R:0 < A:5
          shortFrozen: ['acc_b|ag2601', 'acc_a|rb2601'], // A:0 < R:1
          shortOpenPrice: ['acc_b|ag2601', 'acc_a|rb2601'], // A:3200 < R:3300
          shortPrice: ['acc_a|rb2601', 'acc_b|ag2601'], // R:3800 < A:3900
        }
        for (const key of POSITION_DETAIL_KEYS) {
          const [first, second] = detailExpected[key]!
          await clickSort(w, 'positions', key)
          expect(ariaSort(w, 'positions', key), `${key} asc aria`).toBe('ascending')
          expect(positionRowKeys(w), `${key} asc`).toEqual(['acc_c|cu2601', first, second])
          await clickSort(w, 'positions', key)
          expect(ariaSort(w, 'positions', key), `${key} desc aria`).toBe('descending')
          expect(positionRowKeys(w), `${key} desc`).toEqual([second, first, 'acc_c|cu2601'])
          await clickSort(w, 'positions', key)
          expect(positionRowKeys(w), `${key} cancel`).toEqual(defaultOrder)
        }
        w.unmount()
      })

      it('资金状态按状态机定义序排序：idle → indeterminate → loading → done → failed（不是展示文案字典序）', async () => {
        const ids = ['acc_idle', 'acc_indeterminate', 'acc_loading', 'acc_done', 'acc_failed']
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse(
          ids.map(accountId => account({ account_id: accountId })),
        ))
        mockAccounts(ids)
        applyFundLogin('acc_idle', { min: 0, max: 10, current: 0 })
        applyFundLogin('acc_indeterminate', { min: 0, max: 0, current: 0 })
        applyFundLogin('acc_loading', { min: 0, max: 10, current: 5 })
        applyFundLogin('acc_done', { min: 0, max: 10, current: 10 })
        applyFundLogin('acc_failed', { min: 0, max: 10, current: 5 }, 'LoginFailed')
        const w = await mountDashboard()
        // 默认 account_id 升序：done < failed < idle < indeterminate < loading
        expect(fundRowKeys(w)).toEqual([
          'acc_done', 'acc_failed', 'acc_idle', 'acc_indeterminate', 'acc_loading',
        ])
        await clickSort(w, 'funds', 'status')
        expect(ariaSort(w, 'funds', 'status')).toBe('ascending')
        expect(fundRowKeys(w)).toEqual([
          'acc_idle', 'acc_indeterminate', 'acc_loading', 'acc_done', 'acc_failed',
        ])
        await clickSort(w, 'funds', 'status')
        expect(ariaSort(w, 'funds', 'status')).toBe('descending')
        expect(sortIndicator(w, 'funds', 'status')).toBe('▼')
        expect(fundRowKeys(w)).toEqual([
          'acc_failed', 'acc_done', 'acc_loading', 'acc_indeterminate', 'acc_idle',
        ])
        w.unmount()
      })

      it('文本按 UTF-8 码点序（非 UTF-16 码元序）：账户展示名排序与显示同源', async () => {
        const FULLWIDTH_A = '\uFF21' // Ａ：码点 65313（UTF-16 0xFF21）
        const GRIN = '\u{1F600}' // 😀：码点 128512（UTF-16 代理对 0xD83D 0xDE00）
        mockAccounts(['acc_a', 'acc_b', 'acc_c'], {
          acc_a: GRIN,
          acc_b: FULLWIDTH_A,
          acc_c: 'B',
        })
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
          account({ account_id: 'acc_a' }),
          account({ account_id: 'acc_b' }),
          account({ account_id: 'acc_c' }),
        ]))
        const w = await mountDashboard()
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_b', 'acc_c'])
        expect(cell(fundRow(w, 'acc_a'), 'funds', 'fundAccount').text()).toBe(GRIN)
        expect(cell(fundRow(w, 'acc_b'), 'funds', 'fundAccount').text()).toBe(FULLWIDTH_A)
        await clickSort(w, 'funds', 'fundAccount')
        // 码点升序：'B'(66) < 'Ａ'(65313) < '😀'(128512)；若用 JS '<'（UTF-16 码元）会把 😀(0xD83D) 排在 Ａ(0xFF21) 前
        expect(fundRowKeys(w)).toEqual(['acc_c', 'acc_b', 'acc_a'])
        await clickSort(w, 'funds', 'fundAccount')
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_b', 'acc_c'])
        w.unmount()
      })

      it('本机持久化（匿名键）：写入 / 重新 mount 恢复 / 两表互不串台 / 取消清条目 / 不上行', async () => {
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          position({ account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Long', volume: 2, seq: 10 }),
          position({ account_id: 'acc_b', instrument_id: 'ag2601', direction: 'Long', volume: 5, seq: 11 }),
        ]))
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
          account({ account_id: 'acc_a', balance: 100 }),
          account({ account_id: 'acc_b', balance: 300 }),
          account({ account_id: 'acc_c', balance: 200 }),
        ]))
        const w = await mountDashboard()
        await clickSort(w, 'funds', 'balance')
        await clickSort(w, 'positions', 'instrument')
        expect(rowSortStorage()).toEqual({
          'dashboard:funds': { key: 'balance', dir: 'asc' },
          'dashboard:positions': { key: 'instrument', dir: 'asc' },
        })
        expect(rowSortStorage()).not.toHaveProperty('dashboard:orders')
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_c', 'acc_b'])
        expect(positionRowKeys(w)).toEqual(['acc_b|ag2601', 'acc_a|rb2601'])
        expect(userPreferencesApi.put).not.toHaveBeenCalled()
        w.unmount()

        // 重新 mount（刷新）：排序状态 / 指示器 / aria-sort / 行序恢复
        const w2 = await mountDashboard()
        expect(ariaSort(w2, 'funds', 'balance')).toBe('ascending')
        expect(sortIndicator(w2, 'funds', 'balance')).toBe('▲')
        expect(fundRowKeys(w2)).toEqual(['acc_a', 'acc_c', 'acc_b'])
        expect(ariaSort(w2, 'positions', 'instrument')).toBe('ascending')
        expect(sortIndicator(w2, 'positions', 'instrument')).toBe('▲')
        expect(positionRowKeys(w2)).toEqual(['acc_b|ag2601', 'acc_a|rb2601'])
        // 两表互不串台：未排的列仍是 none
        expect(ariaSort(w2, 'funds', 'fundAccount')).toBe('none')
        expect(ariaSort(w2, 'positions', 'diff')).toBe('none')
        // 取消持仓排序：只删 positions 条目，funds 条目保留
        await clickSort(w2, 'positions', 'instrument')
        await clickSort(w2, 'positions', 'instrument')
        expect(ariaSort(w2, 'positions', 'instrument')).toBe('none')
        expect(positionRowKeys(w2)).toEqual(['acc_a|rb2601', 'acc_b|ag2601'])
        expect(rowSortStorage()).toEqual({ 'dashboard:funds': { key: 'balance', dir: 'asc' } })
        // 再取消资金：条目删空 → 整个存储键移除
        await clickSort(w2, 'funds', 'balance')
        await clickSort(w2, 'funds', 'balance')
        expect(ariaSort(w2, 'funds', 'balance')).toBe('none')
        expect(fundRowKeys(w2)).toEqual(['acc_a', 'acc_b', 'acc_c'])
        expect(localStorage.getItem(ROW_SORT_STORAGE_KEY)).toBeNull()
        expect(userPreferencesApi.put).not.toHaveBeenCalled()
        w2.unmount()
      })

      it('排序持久化按用户隔离：loginAs(1) 写 :1，loginAs(2) 读不到上一用户排序，切回 1 恢复', async () => {
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
          account({ account_id: 'acc_a', balance: 100 }),
          account({ account_id: 'acc_b', balance: 300 }),
          account({ account_id: 'acc_c', balance: 200 }),
        ]))
        loginAs(1)
        const w1 = await mountDashboard()
        await clickSort(w1, 'funds', 'balance')
        expect(fundRowKeys(w1)).toEqual(['acc_a', 'acc_c', 'acc_b'])
        expect(rowSortStorage(':1')).toEqual({ 'dashboard:funds': { key: 'balance', dir: 'asc' } })
        expect(localStorage.getItem(ROW_SORT_STORAGE_KEY)).toBeNull()
        expect(userPreferencesApi.put).not.toHaveBeenCalled()
        w1.unmount()

        loginAs(2)
        const w2 = await mountDashboard()
        expect(ariaSort(w2, 'funds', 'balance')).toBe('none')
        expect(sortIndicator(w2, 'funds', 'balance')).toBe('')
        expect(fundRowKeys(w2)).toEqual(['acc_a', 'acc_b', 'acc_c'])
        expect(localStorage.getItem(`${ROW_SORT_STORAGE_KEY}:2`)).toBeNull()
        // 用户 2 点击排序写 :2，不覆盖用户 1 的条目
        await clickSort(w2, 'funds', 'balance')
        expect(rowSortStorage(':2')).toEqual({ 'dashboard:funds': { key: 'balance', dir: 'asc' } })
        expect(rowSortStorage(':1')).toEqual({ 'dashboard:funds': { key: 'balance', dir: 'asc' } })
        w2.unmount()

        loginAs(1)
        const w3 = await mountDashboard()
        expect(ariaSort(w3, 'funds', 'balance')).toBe('ascending')
        expect(sortIndicator(w3, 'funds', 'balance')).toBe('▲')
        expect(fundRowKeys(w3)).toEqual(['acc_a', 'acc_c', 'acc_b'])
        w3.unmount()
      })

      it('实时重排（资金）：按稳定列 fundAccount 排序时余额更新不移动；按可变列 balance 排序时立即归位', async () => {
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
          account({ account_id: 'acc_a', balance: 100, seq: 10 }),
          account({ account_id: 'acc_b', balance: 200, seq: 11 }),
          account({ account_id: 'acc_c', balance: 300, seq: 12 }),
        ]))
        const w = await mountDashboard()
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_b', 'acc_c'])
        // 按稳定列 fundAccount 升序：更新 acc_b 余额（非排序键）→ 行序不变
        await clickSort(w, 'funds', 'fundAccount')
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_b', 'acc_c'])
        const store = useTdTradingAccountsStore()
        store.applyTradingAccountEvent(account({ account_id: 'acc_b', balance: 900, seq: 20 }))
        await nextTick()
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_b', 'acc_c'])
        expect(ariaSort(w, 'funds', 'fundAccount')).toBe('ascending')
        expect(sortIndicator(w, 'funds', 'fundAccount')).toBe('▲')
        // 取消 fundAccount 排序，改按可变列 balance 升序
        await clickSort(w, 'funds', 'fundAccount')
        await clickSort(w, 'funds', 'fundAccount')
        expect(ariaSort(w, 'funds', 'fundAccount')).toBe('none')
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_b', 'acc_c'])
        await clickSort(w, 'funds', 'balance')
        // 值：acc_a=100, acc_b=900, acc_c=300 → 升序 [acc_a, acc_c, acc_b]
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_c', 'acc_b'])
        // 更新 acc_a 余额 100 → 1000（seq 更大）→ 立即归位 [acc_c(300), acc_b(900), acc_a(1000)]
        store.applyTradingAccountEvent(account({ account_id: 'acc_a', balance: 1000, seq: 21 }))
        await nextTick()
        expect(fundRowKeys(w)).toEqual(['acc_c', 'acc_b', 'acc_a'])
        // 更新 acc_b 余额 900 → 40 → 立即归位 [acc_b(40), acc_c(300), acc_a(1000)]
        store.applyTradingAccountEvent(account({ account_id: 'acc_b', balance: 40, seq: 22 }))
        await nextTick()
        expect(fundRowKeys(w)).toEqual(['acc_b', 'acc_c', 'acc_a'])
        expect(ariaSort(w, 'funds', 'balance')).toBe('ascending')
        expect(sortIndicator(w, 'funds', 'balance')).toBe('▲')
        w.unmount()
      })

      it('实时重排（持仓）：按稳定列 instrument 排序时成交量更新不移动；按可变列 accountNet 排序时立即归位', async () => {
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          position({ account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Long', volume: 2, seq: 10 }),
          position({ account_id: 'acc_a', instrument_id: 'ag2601', direction: 'Short', volume: 3, seq: 11 }),
          position({ account_id: 'acc_b', instrument_id: 'cu2601', direction: 'Long', volume: 4, seq: 12 }),
        ]))
        const w = await mountDashboard()
        // 默认 (account, instrument) 升序
        expect(positionRowKeys(w)).toEqual(['acc_a|ag2601', 'acc_a|rb2601', 'acc_b|cu2601'])
        // 按稳定列 instrument 升序：ag(acc_a), cu(acc_b), rb(acc_a)
        await clickSort(w, 'positions', 'instrument')
        expect(positionRowKeys(w)).toEqual(['acc_a|ag2601', 'acc_b|cu2601', 'acc_a|rb2601'])
        const store = useTdPositionsStore()
        // ag2601 空 3 → 9（同账户/同合约/同方向，seq 更大；排序键 instrument 未变）→ 行序不变
        store.applyPositionEvent(position({
          account_id: 'acc_a', instrument_id: 'ag2601', direction: 'Short', volume: 9, seq: 20,
        }))
        await nextTick()
        expect(positionRowKeys(w)).toEqual(['acc_a|ag2601', 'acc_b|cu2601', 'acc_a|rb2601'])
        expect(ariaSort(w, 'positions', 'instrument')).toBe('ascending')
        expect(sortIndicator(w, 'positions', 'instrument')).toBe('▲')
        // 切到可变列 accountNet（净仓 ag=-9, cu=4, rb=2）→ 升序 [ag, rb, cu]
        await clickSort(w, 'positions', 'accountNet')
        expect(ariaSort(w, 'positions', 'instrument')).toBe('none')
        expect(ariaSort(w, 'positions', 'accountNet')).toBe('ascending')
        expect(positionRowKeys(w)).toEqual(['acc_a|ag2601', 'acc_a|rb2601', 'acc_b|cu2601'])
        // rb2601 多 2 → 15（seq 21 > 10）→ 净仓 15；升序 [ag(-9), cu(4), rb(15)] 立即重排
        store.applyPositionEvent(position({
          account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Long', volume: 15, seq: 21,
        }))
        await nextTick()
        expect(positionRowKeys(w)).toEqual(['acc_a|ag2601', 'acc_b|cu2601', 'acc_a|rb2601'])
        expect(ariaSort(w, 'positions', 'accountNet')).toBe('ascending')
        w.unmount()
      })

      it('同值 tie-break：持仓按 account|instrument、资金按 account_id 恒升序（降序时也不反转）', async () => {
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          position({ account_id: 'acc_b', instrument_id: 'ag2601', direction: 'Long', volume: 5, seq: 12 }),
          position({ account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Long', volume: 5, seq: 10 }),
          position({ account_id: 'acc_a', instrument_id: 'ag2601', direction: 'Long', volume: 2, seq: 11 }),
        ]))
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
          account({ account_id: 'acc_b', balance: 500 }),
          account({ account_id: 'acc_a', balance: 500 }),
          account({ account_id: 'acc_c', balance: 100 }),
        ]))
        const w = await mountDashboard()
        // 持仓默认序：(account, instrument) 升序
        expect(positionRowKeys(w)).toEqual(['acc_a|ag2601', 'acc_a|rb2601', 'acc_b|ag2601'])
        await clickSort(w, 'positions', 'accountNet')
        // 升序：2 → acc_a|ag2601，同值 5 按合并键升序 [acc_a|rb2601, acc_b|ag2601]
        expect(positionRowKeys(w)).toEqual(['acc_a|ag2601', 'acc_a|rb2601', 'acc_b|ag2601'])
        await clickSort(w, 'positions', 'accountNet')
        // 降序：同值 5 仍按合并键升序（不是反转成 acc_b|ag2601 在前），再是 2
        expect(ariaSort(w, 'positions', 'accountNet')).toBe('descending')
        expect(positionRowKeys(w)).toEqual(['acc_a|rb2601', 'acc_b|ag2601', 'acc_a|ag2601'])
        // 资金默认 account_id 升序
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_b', 'acc_c'])
        await clickSort(w, 'funds', 'balance')
        // 升序：100 → acc_c，同值 500 按 account_id 升序 acc_a, acc_b
        expect(fundRowKeys(w)).toEqual(['acc_c', 'acc_a', 'acc_b'])
        await clickSort(w, 'funds', 'balance')
        // 降序：同值 500 仍按 account_id 升序 acc_a, acc_b，再是 acc_c(100)
        expect(ariaSort(w, 'funds', 'balance')).toBe('descending')
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_b', 'acc_c'])
        w.unmount()
      })

      it('未开启排序时默认行序不变；取消排序回同一默认序', async () => {
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          position({ account_id: 'acc_b', instrument_id: 'rb2601', direction: 'Long', volume: 2, seq: 10 }),
          position({ account_id: 'acc_a', instrument_id: 'zn2601', direction: 'Long', volume: 2, seq: 11 }),
        ]))
        setAlertsPayload({
          positions: [
            alertsEntry({
              account_id: 'acc_b', instrument_id: 'rb2601',
              actual_net: 2, strategy_net: 2, position_diff: 0, status: 'matched',
            }),
          ],
        })
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
          account({ account_id: 'acc_c', balance: 100, seq: 12 }),
          account({ account_id: 'acc_a', balance: 300, seq: 10 }),
          account({ account_id: 'acc_b', balance: 200, seq: 11 }),
        ]))
        const w = await mountDashboard()
        // 默认序：持仓 (account, instrument) 升序；资金 account_id 升序（不是 REST 输入序）
        const defaultPositionOrder = ['acc_a|zn2601', 'acc_b|rb2601']
        const defaultFundOrder = ['acc_a', 'acc_b', 'acc_c']
        expect(positionRowKeys(w)).toEqual(defaultPositionOrder)
        expect(fundRowKeys(w)).toEqual(defaultFundOrder)
        expect(ariaSort(w, 'positions', 'instrument')).toBe('none')
        expect(ariaSort(w, 'positions', 'diff')).toBe('none')
        expect(ariaSort(w, 'funds', 'balance')).toBe('none')
        expect(w.find('.ds-sort-header--active').exists()).toBe(false)
        const indicatorTexts = w.findAll('.ds-sort-header__indicator').map(el => el.text())
        expect(indicatorTexts.length).toBeGreaterThan(0)
        expect(indicatorTexts.every(text => text === '')).toBe(true)
        // 排序改变行序，取消后回同一默认序
        await clickSort(w, 'positions', 'instrument')
        expect(positionRowKeys(w)).toEqual(['acc_b|rb2601', 'acc_a|zn2601'])
        await clickSort(w, 'positions', 'instrument')
        expect(positionRowKeys(w)).toEqual(['acc_a|zn2601', 'acc_b|rb2601'])
        await clickSort(w, 'positions', 'instrument')
        expect(positionRowKeys(w)).toEqual(defaultPositionOrder)
        await clickSort(w, 'funds', 'balance')
        expect(fundRowKeys(w)).toEqual(['acc_c', 'acc_b', 'acc_a'])
        await clickSort(w, 'funds', 'balance')
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_b', 'acc_c'])
        await clickSort(w, 'funds', 'balance')
        expect(fundRowKeys(w)).toEqual(defaultFundOrder)
        w.unmount()
      })

      it('列定制兼容：排序不写进列状态对象；隐藏排序列 / 调整列顺序 / 列宽拖拽与重置不清排序；隐藏的多空列排序状态保留', async () => {
        vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
          position({ account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Long', volume: 2, seq: 10 }),
          position({ account_id: 'acc_a', instrument_id: 'ag2601', direction: 'Long', volume: 5, seq: 11 }),
        ]))
        vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
          account({ account_id: 'acc_a', balance: 100 }),
          account({ account_id: 'acc_b', balance: 300 }),
          account({ account_id: 'acc_c', balance: 200 }),
        ]))
        const w = await mountDashboard()
        // 资金按 balance 升序 → [acc_a(100), acc_c(200), acc_b(300)]
        await clickSort(w, 'funds', 'balance')
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_c', 'acc_b'])
        // 隐藏当前排序列 balance：行仍按 balance 排序、存储条目仍在、表头不渲染
        await openSettings(w, 'funds')
        await bodyDom().get('[data-test="td-column-visible-balance"]').trigger('change')
        await nextTick()
        expect(w.find('[data-test="dashboard-funds-head-balance"]').exists()).toBe(false)
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_c', 'acc_b'])
        expect(rowSortStorage()).toEqual({ 'dashboard:funds': { key: 'balance', dir: 'asc' } })
        // 调整列顺序（margin 上移）：排序状态 / 行序不变
        await bodyDom().get('[data-test="td-column-up-margin"]').trigger('click')
        await nextTick()
        expect(dialogColumnKeys()).toEqual([
          'status', 'balance', 'available', 'margin', 'frozen', 'commission', 'withdraw', 'flow',
        ])
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_c', 'acc_b'])
        expect(rowSortStorage()).toEqual({ 'dashboard:funds': { key: 'balance', dir: 'asc' } })
        await closeSettings()
        // 列状态对象只有列定制字段，不含行排序信息
        const fundColumnState = stateMap()['dashboard:funds']!
        expect(Object.keys(fundColumnState).sort()).toEqual(['order', 'version', 'visible', 'widths'])
        expect(JSON.stringify(fundColumnState)).not.toContain('rowSort')
        expect(JSON.stringify(fundColumnState)).not.toContain('"sort"')
        // 重新显示 balance：aria-sort / 指示器恢复，行序不变
        await openSettings(w, 'funds')
        await bodyDom().get('[data-test="td-column-visible-balance"]').trigger('change')
        await nextTick()
        await closeSettings()
        expect(ariaSort(w, 'funds', 'balance')).toBe('ascending')
        expect(sortIndicator(w, 'funds', 'balance')).toBe('▲')
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_c', 'acc_b'])
        // 列宽键盘覆盖 / 重置列宽不改排序
        const widthBefore = headWidth(w, 'funds', 'available')
        await w.get('[data-test="dashboard-funds-resize-available"]').trigger('keydown', { key: 'ArrowRight' })
        await nextTick()
        expect(headWidth(w, 'funds', 'available')).toBe(widthBefore + COLUMN_WIDTH_STEP)
        expect(ariaSort(w, 'funds', 'balance')).toBe('ascending')
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_c', 'acc_b'])
        await openSettings(w, 'funds')
        await bodyDom().get('[data-test="td-column-reset-widths"]').trigger('click')
        await nextTick()
        await closeSettings()
        expect(headWidth(w, 'funds', 'available')).toBe(widthBefore)
        expect(ariaSort(w, 'funds', 'balance')).toBe('ascending')
        expect(fundRowKeys(w)).toEqual(['acc_a', 'acc_c', 'acc_b'])
        w.unmount()

        // 持仓：默认隐藏的多空列（longTotal）也计入 sortableKeys——持久化里的隐藏列排序在读取时保留
        localStorage.setItem(ROW_SORT_STORAGE_KEY, JSON.stringify({
          'dashboard:positions': { key: 'longTotal', dir: 'asc' },
        }))
        const w2 = await mountDashboard()
        // rb2601 多 2 / ag2601 多 5；按 longTotal 升序：rb(2) 在前、ag(5) 在后；列默认隐藏
        expect(w2.find('[data-test="dashboard-positions-head-longTotal"]').exists()).toBe(false)
        expect(positionRowKeys(w2)).toEqual(['acc_a|rb2601', 'acc_a|ag2601'])
        await openSettings(w2, 'positions')
        await togglePositionColumnsInDialog(['longTotal'])
        await closeSettings()
        expect(ariaSort(w2, 'positions', 'longTotal')).toBe('ascending')
        expect(sortIndicator(w2, 'positions', 'longTotal')).toBe('▲')
        expect(positionRowKeys(w2)).toEqual(['acc_a|rb2601', 'acc_a|ag2601'])
        const positionColumnState = stateMap()['dashboard:positions']!
        expect(Object.keys(positionColumnState).sort()).toEqual(['order', 'version', 'visible', 'widths'])
        w2.unmount()
      })
    })
  })

  // ===== #1371：仪表盘委托表行排序（服务端排序窗口 + 实时重排；契约 rest §2.9.2 / §4）
  // TDD 反向验证：本 describe 的用例先在旧实现（无排序入口 / 无 setSortQuery 透传）上取红，
  // 再随本票改动转绿（.cache/1371/impl-orders-{red,green}.log）。
  describe('#1371 仪表盘委托表行排序（服务端排序窗口 + 实时重排）', () => {
    /** 行排序本地存储键（字面值，独立于实现常量；匿名无后缀 / 登录用户带 `:<user_id>`） */
    const ROW_SORT_STORAGE_KEY = 'dztrader:table-row-sort:v1'
    /** 委托表可排数据列（固定核心「合约」+ 8 个可调数据列；「操作」列不可排） */
    const ORDER_SORT_KEYS = [
      'orderContract', 'source', 'account', 'direction', 'filled',
      'price', 'avgPrice', 'time', 'status',
    ] as const
    const ORDER_SORT_LABELS = ['合约', '策略ID', '账户', '买卖', '已成/总', '价格', '均价', '时间', '状态'] as const

    type W = Awaited<ReturnType<typeof mountDashboard>>
    type RowWrapper = Omit<DOMWrapper<Element>, 'exists'>

    /** 当前展示的委托行 order_id 序列（DOM 顺序；`data-order-id` 钩子） */
    function orderRowIds(wrapper: W): number[] {
      return wrapper.findAll('[data-test="dashboard-order-row"]')
        .map(row => Number(row.attributes('data-order-id')))
    }

    function orderRowEl(wrapper: W, orderId: number): RowWrapper {
      const row = wrapper.findAll('[data-test="dashboard-order-row"]')
        .find(item => item.attributes('data-order-id') === String(orderId))
      if (!row) throw new Error(`order row not found: ${orderId}`)
      return row
    }

    /** 委托表当前 aria-sort（th 上的可访问语义；操作列应为 undefined） */
    function orderAriaSort(wrapper: W, key: string): string | undefined {
      return wrapper.get(`[data-test="dashboard-orders-head-${key}"]`).attributes('aria-sort')
    }

    function orderSortIndicator(wrapper: W, key: string): string {
      return wrapper.get(`[data-test="dashboard-orders-sort-${key}"]`).get('.ds-sort-header__indicator').text()
    }

    async function clickOrderSort(wrapper: W, key: string): Promise<void> {
      await wrapper.get(`[data-test="dashboard-orders-sort-${key}"]`).trigger('click')
      await nextTick()
      await flushPromises()
      await nextTick()
    }

    /** 列宽（px，来自 style.width；与 aria-valuenow / 数据单元格同源） */
    function orderHeadWidth(wrapper: W, key: string): number {
      return Number.parseFloat((wrapper.get(`[data-test="dashboard-orders-head-${key}"]`).element as HTMLElement).style.width)
    }

    /** 列状态存储页条（dashboard:orders；独立 oracle 读字面键） */
    const columnStateMap = (suffix = ''): Record<string, Record<string, unknown>> =>
      JSON.parse(localStorage.getItem(`${TABLE_COLUMN_STATE_STORAGE_KEY}${suffix}`) ?? '{}')

    /** 最后一次请求的 query 快照 */
    function lastCall(calls: Array<Record<string, unknown>>): Record<string, unknown> {
      return calls[calls.length - 1]!
    }

    /**
     * #1424：排序窗口大用例的共享夹具——全集 250 条：默认响应窗 = ids 51..250；
     * time = (251 - id) * 10（id 250 最早 00:00:10，id 1 最晚 00:41:40）
     * → 按 time 升序的服务端前 200 = ids 250..51，降序 = ids 1..200，三者与默认窗（51..250）都不同：
     * ① 窗口内排序会错给出 200..1；② 取消排序若没回默认请求/默认序，行序会与降序混同。
     * 返回请求快照数组（`calls[0]` = 挂载首页请求，之后每次点击追加快照）。
     */
    function sortWindowFixture(): Array<Record<string, unknown>> {
      const allOrders = Array.from({ length: 250 }, (_, index) => {
        const id = index + 1
        return order({
          order_id: id,
          time: (251 - id) * 10,
          seq: id,
          // store 默认 sort_key 降序 = order_id 升序（默认窗 51..250 展示为 51..250）
          sort_key: String(1000 - id).padStart(4, '0'),
        })
      })
      const calls: Array<Record<string, unknown>> = []
      vi.mocked(tdApi.getOrders).mockImplementation(async (query) => {
        calls.push({ ...(query as Record<string, unknown>) })
        if (query?.sort === 'time') {
          const sorted = [...allOrders].sort((a, b) => a.time - b.time || a.order_id - b.order_id)
          const items = query.dir === 'desc' ? sorted.slice(-200).reverse() : sorted.slice(0, 200)
          return orderListResponse(items)
        }
        return orderListResponse(allOrders.slice(50))
      })
      return calls
    }

    /**
     * #1424：经既有本机持久化接缝预置排序态（`ROW_SORT_STORAGE_KEY` 字面键），
     * 让拆出的后半段从上一态起跑，避免整条三态循环挤在单个用例触发 5000ms 绝对超时。
     */
    function seedRowSort(key: string, dir: 'asc' | 'desc'): void {
      localStorage.setItem(ROW_SORT_STORAGE_KEY, JSON.stringify({
        'dashboard:orders': { key, dir },
      }))
    }

    /** 委托 WS 批量合并的手动调度器（10Hz 定时器换成可控回调；每个用例后复位默认） */
    let batchCallback: (() => void) | null = null
    beforeEach(() => {
      batchCallback = null
      __setTdBatchSchedulerForTests({
        set: (callback: () => void) => { batchCallback = callback; return 1 },
        clear: () => { batchCallback = null },
      })
    })
    afterEach(() => {
      __resetTdBatchSchedulerForTests()
      batchCallback = null
    })

    async function flushOrderBatch(): Promise<void> {
      const callback = batchCallback
      batchCallback = null
      if (callback) callback()
      await nextTick()
      await flushPromises()
    }

    /** 登录态（带 user.id → 行排序持久化走 `:<user_id>` 命名空间） */
    function setViewerLogin(id: number, role: 'admin' | 'user' = 'admin'): void {
      useAuthStore().user = {
        id,
        username: 'viewer',
        display_name: 'Viewer',
        email: '',
        role,
        status: 'online',
        created_at: '2026-01-01T00:00:00Z',
      }
    }

    it('9 个数据列（含固定核心「合约」）都有排序入口与初始 aria-sort=none；操作列无入口无 aria-sort；按钮与列宽手柄同级', async () => {
      vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
        order({ order_id: 1, instrument_id: 'rb2601', sort_key: 'k-1' }),
      ]))
      const w = await mountDashboard()
      expect(orderRowIds(w)).toEqual([1])
      for (const [index, key] of ORDER_SORT_KEYS.entries()) {
        const th = w.get(`[data-test="dashboard-orders-head-${key}"]`)
        expect(th.attributes('aria-sort'), `orders/${key} aria-sort`).toBe('none')
        const button = w.get(`[data-test="dashboard-orders-sort-${key}"]`)
        expect(button.element.tagName, `orders/${key} 原生 button`).toBe('BUTTON')
        expect(button.classes(), `orders/${key} 排序按钮类`).toContain('ds-sort-header')
        expect(button.attributes('type'), `orders/${key} type`).toBe('button')
        expect(button.attributes('title'), `orders/${key} title`).toBe('点击排序：升序 → 降序 → 默认')
        expect(button.attributes('data-test'), `orders/${key} data-test`).toBe(`dashboard-orders-sort-${key}`)
        expect(button.get('.ds-sort-header__indicator').text(), `orders/${key} 指示器初始为空`).toBe('')
        // 排序按钮与列宽手柄同级（都是 th 的直接子节点），手柄不嵌在按钮里；表头文案仍只是列标签
        expect(button.element.parentElement, `orders/${key} 按钮挂在 th 上`).toBe(th.element)
        expect(button.find('.ds-col-resizer').exists()).toBe(false)
        expect(th.get(`[data-test="dashboard-orders-resize-${key}"]`).element.parentElement, `orders/${key} 手柄挂在 th 上`).toBe(th.element)
        expect(th.text(), `orders/${key} 表头文案`).toBe(ORDER_SORT_LABELS[index])
      }
      // 管理员「操作」列不可排：无排序按钮、无 aria-sort
      const opTh = w.get('[data-test="dashboard-orders-head-action"]')
      expect(opTh.attributes('aria-sort')).toBeUndefined()
      expect(opTh.find('.ds-sort-header').exists()).toBe(false)
      expect(opTh.findAll('button, input')).toHaveLength(0)
      // 未开启排序：初始请求不带 sort / dir 键（既有请求形状不变）
      const firstQuery = vi.mocked(tdApi.getOrders).mock.calls[0]![0] as Record<string, unknown>
      expect('sort' in firstQuery).toBe(false)
      expect('dir' in firstQuery).toBe(false)
      w.unmount()
    })

    // flake 稳定化（#1424）：原单用例在并行负载下会超过 vitest 默认 5000ms 绝对超时；按
    // docs/agents/flaky-tests.md 规则 4 拆成三段（默认 → 升序 / 升序 → 降序 / 降序 → 取消），
    // 后两段经既有持久化接缝预置上一态；三段合起来仍覆盖原用例逐条断言与三态循环。
    // 反向验证与两次 gate frontend 的负载条件 / 实测耗时证据见 #1424。
    it('开启排序按服务端排序窗口请求并展示前 200 条（不是窗口内排序）：默认窗 → 升序（#1424 拆分：三态循环第 1 段）', async () => {
      const calls = sortWindowFixture()
      const w = await mountDashboard()
      // 未开启排序：默认请求不带 sort/dir；展示默认窗前 200（默认行序 51..250）
      expect(orderRowIds(w)).toHaveLength(200)
      expect(orderRowIds(w)).toEqual(Array.from({ length: 200 }, (_, i) => i + 51))
      expect('sort' in calls[0]!).toBe(false)
      expect('dir' in calls[0]!).toBe(false)

      // 升序：请求携带 sort=time&dir=asc；展示服务端排序窗（ids 250..51），不是对默认窗 51..250 做窗口内排序
      await clickOrderSort(w, 'time')
      expect(lastCall(calls)).toMatchObject({ sort: 'time', dir: 'asc', limit: 200 })
      expect(orderRowIds(w)).toEqual(Array.from({ length: 200 }, (_, i) => 250 - i))
      expect(orderAriaSort(w, 'time')).toBe('ascending')
      expect(orderSortIndicator(w, 'time')).toBe('▲')
      w.unmount()
    })

    it('三态循环：升序 → 降序按服务端排序窗口请求并展示前 200 条（#1424 拆分：三态循环第 2 段）', async () => {
      seedRowSort('time', 'asc')
      const calls = sortWindowFixture()
      const w = await mountDashboard()
      // 预置升序态：挂载首页请求即带 sort=time&dir=asc，展示升序服务端窗 / 指示器
      expect(calls[0]).toMatchObject({ sort: 'time', dir: 'asc' })
      expect(orderRowIds(w)).toEqual(Array.from({ length: 200 }, (_, i) => 250 - i))
      expect(orderAriaSort(w, 'time')).toBe('ascending')
      expect(orderSortIndicator(w, 'time')).toBe('▲')

      // 降序：请求 sort=time&dir=desc；展示服务端按时间降序的前 200（ids 1..200）
      await clickOrderSort(w, 'time')
      expect(lastCall(calls)).toMatchObject({ sort: 'time', dir: 'desc', limit: 200 })
      expect(orderRowIds(w)).toEqual(Array.from({ length: 200 }, (_, i) => i + 1))
      expect(orderAriaSort(w, 'time')).toBe('descending')
      expect(orderSortIndicator(w, 'time')).toBe('▼')
      w.unmount()
    })

    it('三态取消：降序 → 取消排序回默认请求与默认行序（#1424 拆分：三态循环第 3 段）', async () => {
      seedRowSort('time', 'desc')
      const calls = sortWindowFixture()
      const w = await mountDashboard()
      // 预置降序态：挂载首页请求即带 sort=time&dir=desc，展示降序前 200（ids 1..200）
      expect(calls[0]).toMatchObject({ sort: 'time', dir: 'desc' })
      expect(orderRowIds(w)).toEqual(Array.from({ length: 200 }, (_, i) => i + 1))
      expect(orderAriaSort(w, 'time')).toBe('descending')
      expect(orderSortIndicator(w, 'time')).toBe('▼')

      // 三态取消：请求不带 sort/dir，回默认窗与默认行序（51..250，区别于此前的降序 1..200）；
      // aria-sort / 指示器复位
      await clickOrderSort(w, 'time')
      const last = lastCall(calls)
      expect('sort' in last).toBe(false)
      expect('dir' in last).toBe(false)
      expect(orderRowIds(w)).toEqual(Array.from({ length: 200 }, (_, i) => i + 51))
      expect(orderAriaSort(w, 'time')).toBe('none')
      expect(orderSortIndicator(w, 'time')).toBe('')
      w.unmount()
    })

    it('9 个可排数据列的 sort/dir 请求映射逐列对得上服务端白名单（契约 rest §2.9.2 委托白名单）', async () => {
      const rows = [
        order({ order_id: 1, sort_key: 'k-1' }),
        order({ order_id: 2, sort_key: 'k-2' }),
      ]
      const calls: Array<Record<string, unknown>> = []
      vi.mocked(tdApi.getOrders).mockImplementation(async (query) => {
        calls.push({ ...(query as Record<string, unknown>) })
        return orderListResponse(rows)
      })
      const w = await mountDashboard()
      // 独立 oracle：委托白名单字段名（rest §2.9.2），不 import 实现常量
      const mapping: Array<readonly [string, string]> = [
        ['orderContract', 'instrument_id'],
        ['source', 'strategy_id'],
        ['account', 'account_id'],
        ['direction', 'direction'],
        ['filled', 'volume_traded'],
        ['price', 'price'],
        ['avgPrice', 'avg_price'],
        ['time', 'time'],
        ['status', 'status'],
      ]
      for (const [key, field] of mapping) {
        await clickOrderSort(w, key)
        const query = lastCall(calls)
        expect(query.sort, `orders/${key} sort 字段`).toBe(field)
        expect(query.dir, `orders/${key} dir`).toBe('asc')
      }
      // 初始 1 次 + 9 列各切换 1 次重拉
      expect(calls).toHaveLength(10)
      w.unmount()
    })

    it('时间列按交易日内秒排序（夜盘跨午夜 21:00 在次日 01:00 前），不按显示串 / 墙钟秒；显示格式不变', async () => {
      const e = order({ order_id: 4, time: -1, seq: 4, sort_key: 'k-4' })       // 缺失 → -1
      const d = order({ order_id: 3, time: 64800, seq: 3, sort_key: 'k-3' })    // 18:00:00 → 0
      const a = order({ order_id: 1, time: 75600, seq: 1, sort_key: 'k-1' })    // 21:00:00 → 10800
      const b = order({ order_id: 2, time: 3600, seq: 2, sort_key: 'k-2' })     // 01:00:00 → 25200
      const c = order({ order_id: 5, time: 7200, seq: 5, sort_key: 'k-5' })     // 02:00:00 → 28800
      vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([a, b, c, d, e]))
      const w = await mountDashboard()
      await clickOrderSort(w, 'time')
      // 升序：-1 → 18:00(0) → 21:00(10800) → 01:00(25200) → 02:00(28800)
      expect(orderRowIds(w)).toEqual([4, 3, 1, 2, 5])
      expect(w.findAll('[data-test="dashboard-orders-cell-time"]').map(td => td.text()))
        .toEqual(['—', '18:00:00', '21:00:00', '01:00:00', '02:00:00'])
      // 降序：整体反转（-1 回末位）
      await clickOrderSort(w, 'time')
      expect(orderRowIds(w)).toEqual([5, 2, 1, 3, 4])
      expect(w.findAll('[data-test="dashboard-orders-cell-time"]').map(td => td.text()))
        .toEqual(['02:00:00', '01:00:00', '21:00:00', '18:00:00', '—'])
      w.unmount()
    })

    it('同值 tie-break 用 order_id 数值升序（2 在 10 之前；降序时也不反转）', async () => {
      vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
        order({ order_id: 10, price: 3500, seq: 10, sort_key: 'k-10' }),
        order({ order_id: 2, price: 3500, seq: 2, sort_key: 'k-2' }),
        order({ order_id: 3, price: 3600, seq: 3, sort_key: 'k-3' }),
        order({ order_id: 1, price: 3500, seq: 1, sort_key: 'k-1' }),
      ]))
      const w = await mountDashboard()
      await clickOrderSort(w, 'price')
      // 升序：3500 组按 order_id 数值序 [1, 2, 10]（文本序会得 1, 10, 2），再 3600 的 3
      expect(orderRowIds(w)).toEqual([1, 2, 10, 3])
      await clickOrderSort(w, 'price')
      // 降序：3600 的 3 在前；3500 同值仍按 order_id 升序 [1, 2, 10]（不反转）
      expect(orderRowIds(w)).toEqual([3, 1, 2, 10])
      w.unmount()
    })

    it('枚举列按定义序排序（direction: Long/Short/Net/Unknown；status: 契约 §2.9.3 列示顺序，Unknown 最后）', async () => {
      const rows = [
        order({ order_id: 1, direction: 'Unknown', status: 'Unknown', seq: 1, sort_key: 'k-1' }),
        order({ order_id: 2, direction: 'Net', status: 'Cancelled', seq: 2, sort_key: 'k-2' }),
        order({ order_id: 3, direction: 'Long', status: 'Submitting', seq: 3, sort_key: 'k-3' }),
        order({ order_id: 4, direction: 'Net', status: 'PartTradedCancelled', seq: 4, sort_key: 'k-4' }),
        order({ order_id: 5, direction: 'Short', status: 'PartTraded', seq: 5, sort_key: 'k-5' }),
        order({ order_id: 6, direction: 'Long', status: 'Rejected', seq: 6, sort_key: 'k-6' }),
        order({ order_id: 7, direction: 'Unknown', status: 'NotTraded', seq: 7, sort_key: 'k-7' }),
        order({ order_id: 8, direction: 'Short', status: 'AllTraded', seq: 8, sort_key: 'k-8' }),
      ]
      vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse(rows))
      const w = await mountDashboard()
      await clickOrderSort(w, 'direction')
      // Long(3,6) → Short(5,8) → Net(2,4) → Unknown(1,7)；同组内 order_id 升序
      expect(orderRowIds(w)).toEqual([3, 6, 5, 8, 2, 4, 1, 7])
      await clickOrderSort(w, 'direction')
      // 降序整列反转：Unknown → Net → Short → Long；同组 tie-break 仍升序
      expect(orderRowIds(w)).toEqual([1, 7, 2, 4, 5, 8, 3, 6])
      await clickOrderSort(w, 'status')
      // Submitting(3) → NotTraded(7) → PartTraded(5) → AllTraded(8) → Cancelled(2) → Rejected(6)
      // → PartTradedCancelled(4) → Unknown(1)
      expect(orderRowIds(w)).toEqual([3, 7, 5, 8, 2, 6, 4, 1])
      await clickOrderSort(w, 'status')
      // 降序反转（Unknown 到最前）
      expect(orderRowIds(w)).toEqual([1, 4, 6, 2, 8, 5, 7, 3])
      w.unmount()
    })

    it('实时重排：按时间 / 合约 / 账户 / 策略 / 价格 / 买卖等稳定列排序时，成交/状态/均价更新只改单元格、不移动行', async () => {
      const o1 = order({
        order_id: 1, instrument_id: 'rb2601', account_id: 'acc_b', strategy_id: '/b',
        direction: 'Long', price: 3500, time: 75600, status: 'NotTraded',
        volume: 10, volume_traded: 0, avg_price: null, seq: 10, sort_key: 'k-1',
      })
      const o2 = order({
        order_id: 2, instrument_id: 'ag2601', account_id: 'acc_a', strategy_id: '/a',
        direction: 'Short', price: 3600, time: 3600, status: 'PartTraded',
        volume: 10, volume_traded: 3, avg_price: 3601, seq: 11, sort_key: 'k-2',
      })
      const o3 = order({
        order_id: 3, instrument_id: 'cu2601', account_id: 'acc_c', strategy_id: '/c',
        direction: 'Net', price: 3400, time: 7200, status: 'AllTraded',
        volume: 10, volume_traded: 10, avg_price: 3401, seq: 12, sort_key: 'k-3',
      })
      vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([o3, o1, o2]))
      const w = await mountDashboard()
      const store = useTdOrdersStore()
      const cases: Array<{ key: string; expected: number[] }> = [
        { key: 'time', expected: [1, 2, 3] },          // 21:00(10800) → 01:00(25200) → 02:00(28800)
        { key: 'orderContract', expected: [2, 3, 1] }, // ag2601 < cu2601 < rb2601
        { key: 'account', expected: [2, 1, 3] },       // account_id: acc_a < acc_b < acc_c
        { key: 'source', expected: [2, 1, 3] },        // strategy_id: /a < /b < /c
        { key: 'price', expected: [3, 1, 2] },         // 3400 < 3500 < 3600
        { key: 'direction', expected: [1, 2, 3] },     // Long < Short < Net
      ]
      let seq = 20
      for (const { key, expected } of cases) {
        await clickOrderSort(w, key)
        expect(orderRowIds(w), `按 ${key} 升序`).toEqual(expected)
        // WS 成交 / 状态 / 均价更新（排序键未变）→ 只更新单元格、行序不动
        store.applyOrderEvent(order({
          ...o2, status: 'AllTraded', volume_traded: 7, avg_price: 3602, seq: seq++,
        }))
        await flushOrderBatch()
        expect(orderRowIds(w), `按 ${key} 排序时成交更新不移动行`).toEqual(expected)
      }
      // 单元格确实是新值（不是行没更新）
      const row2 = orderRowEl(w, 2)
      expect(row2.get('[data-test="dashboard-orders-cell-filled"]').text()).toBe('7/10')
      expect(row2.get('[data-test="dashboard-orders-cell-status"]').text()).toBe('全部成交')
      expect(row2.get('[data-test="dashboard-orders-cell-avgPrice"]').text()).toBe('3602.0')
      w.unmount()
    })

    it('实时重排：按状态 / 均价 / 已成交等可变列排序时，值变化的行立即归位（未成交均价按空值）', async () => {
      const o1 = order({
        order_id: 1, status: 'NotTraded', volume: 10, volume_traded: 0,
        avg_price: 9999, seq: 10, sort_key: 'k-1',
      })
      // o2：已成交 3，均价 3601；o3：已成交 10，均价 3401
      const o2 = order({
        order_id: 2, status: 'PartTraded', volume: 10, volume_traded: 3,
        avg_price: 3601, seq: 11, sort_key: 'k-2',
      })
      const o3 = order({
        order_id: 3, status: 'AllTraded', volume: 10, volume_traded: 10,
        avg_price: 3401, seq: 12, sort_key: 'k-3',
      })
      vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([o3, o1, o2]))
      const w = await mountDashboard()
      const store = useTdOrdersStore()

      // 状态定义序：NotTraded(1) o1 → PartTraded(2) o2 → AllTraded(3) o3
      await clickOrderSort(w, 'status')
      expect(orderRowIds(w)).toEqual([1, 2, 3])
      // o1 状态转 Rejected（定义序在 AllTraded 之后）→ 立即归位到末尾
      store.applyOrderEvent(order({ ...o1, status: 'Rejected', seq: 20 }))
      await flushOrderBatch()
      expect(orderRowIds(w)).toEqual([2, 3, 1])

      // 均价升序：o1 未成交（volume_traded=0，avg_price 非空 9999 仍按空值最小）→ o1 最前，再 o3(3401)、o2(3601)
      await clickOrderSort(w, 'avgPrice')
      expect(orderRowIds(w)).toEqual([1, 3, 2])
      // o2 均价 3601 → 2000（仍已成交）→ 立即归位到 o3 之前
      store.applyOrderEvent(order({ ...o2, avg_price: 2000, seq: 21 }))
      await flushOrderBatch()
      expect(orderRowIds(w)).toEqual([1, 2, 3])

      // 已成交升序：o1 0 → o2 3 → o3 10；o1 成交 0 → 9 后立即归位到 o2 与 o3 之间
      await clickOrderSort(w, 'filled')
      expect(orderRowIds(w)).toEqual([1, 2, 3])
      store.applyOrderEvent(order({ ...o1, status: 'Rejected', volume_traded: 9, seq: 22 }))
      await flushOrderBatch()
      expect(orderRowIds(w)).toEqual([2, 1, 3])
      w.unmount()
    })

    it('新委托（WS 新业务键）按当前排序规则进入对应位置', async () => {
      const o1 = order({ order_id: 1, time: 75600, seq: 10, sort_key: 'k-1' })
      const o2 = order({ order_id: 2, time: 3600, seq: 11, sort_key: 'k-2' })
      const o3 = order({ order_id: 3, time: 7200, seq: 12, sort_key: 'k-3' })
      vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([o3, o1, o2]))
      const w = await mountDashboard()
      await clickOrderSort(w, 'time')
      expect(orderRowIds(w)).toEqual([1, 2, 3]) // 21:00 → 01:00 → 02:00
      const store = useTdOrdersStore()
      // 新委托 order_id 4，报单时间 00:30（1800 → 交易日内秒 23400）→ 落在 21:00(10800) 与 01:00(25200) 之间
      store.applyOrderEvent(order({
        order_id: 4, time: 1800, seq: 50, sort_key: 'k-4', account_id: 'acc_a', date: '20260808',
      }))
      await flushOrderBatch()
      expect(orderRowIds(w)).toEqual([1, 4, 2, 3])
      expect(orderRowEl(w, 4).get('[data-test="dashboard-orders-cell-time"]').text()).toBe('00:30:00')
      w.unmount()
    })

    it('排序窗口仍只展示前 200 条：WS 新委托落在窗内挤掉末位、落在窗外不展示', async () => {
      const all = Array.from({ length: 200 }, (_, index) => {
        const id = index + 1
        return order({
          order_id: id, time: id * 10, seq: id,
          sort_key: String(1000 - id).padStart(4, '0'),
        })
      })
      vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse(all))
      const w = await mountDashboard()
      await clickOrderSort(w, 'time')
      expect(orderRowIds(w)).toEqual(Array.from({ length: 200 }, (_, i) => i + 1))
      const store = useTdOrdersStore()
      // 新委托报单时间 00:00:05（5 秒 → 交易日内秒 21605）早于所有已加载行（21610..23600）→ 排最前、挤掉末位 200
      store.applyOrderEvent(order({ order_id: 301, time: 5, seq: 301, sort_key: 'k-301' }))
      await flushOrderBatch()
      expect(orderRowIds(w)).toHaveLength(200)
      expect(orderRowIds(w)[0]).toBe(301)
      expect(orderRowIds(w)).not.toContain(200)
      const idsAfterInsert = orderRowIds(w)
      expect(idsAfterInsert[idsAfterInsert.length - 1]).toBe(199)
      // 再插入一条时间最晚的委托（17:00:00 → 交易日内秒 82800）→ 落在窗外，展示不变
      store.applyOrderEvent(order({ order_id: 302, time: 61200, seq: 302, sort_key: 'k-302' }))
      await flushOrderBatch()
      expect(orderRowIds(w)).toEqual([301, ...Array.from({ length: 199 }, (_, i) => i + 1)])
      w.unmount()
    })

    it('本机持久化：匿名键写 / 重挂载恢复（首个请求即带持久化排序）/ 取消清条目 / 不上行', async () => {
      const o1 = order({ order_id: 1, time: 75600, seq: 1, sort_key: 'k-1' })
      const o2 = order({ order_id: 2, time: 3600, seq: 2, sort_key: 'k-2' })
      const calls: Array<Record<string, unknown>> = []
      vi.mocked(tdApi.getOrders).mockImplementation(async (query) => {
        calls.push({ ...(query as Record<string, unknown>) })
        return orderListResponse([o2, o1])
      })
      const w = await mountDashboard()
      expect(orderRowIds(w)).toEqual([2, 1]) // 默认 store 序：sort_key 降序 k-2 > k-1
      await clickOrderSort(w, 'time')
      expect(orderRowIds(w)).toEqual([1, 2])
      expect(JSON.parse(localStorage.getItem(ROW_SORT_STORAGE_KEY) ?? '{}')).toEqual({
        'dashboard:orders': { key: 'time', dir: 'asc' },
      })
      expect(lastCall(calls)).toMatchObject({ sort: 'time', dir: 'asc' })
      expect(userPreferencesApi.put).not.toHaveBeenCalled()
      w.unmount()

      // 重新 mount（刷新）：恢复排序状态 / 指示器 / aria-sort；首页请求即携带持久化排序
      calls.length = 0
      const w2 = await mountDashboard()
      expect(calls[0]).toMatchObject({ sort: 'time', dir: 'asc' })
      expect(orderAriaSort(w2, 'time')).toBe('ascending')
      expect(orderSortIndicator(w2, 'time')).toBe('▲')
      expect(orderRowIds(w2)).toEqual([1, 2])
      // 两表互不串台：其它排序列为 none
      expect(orderAriaSort(w2, 'price')).toBe('none')

      // 取消排序：请求不带 sort/dir、回默认行序；条目删空 → 整个存储键移除
      calls.length = 0
      await clickOrderSort(w2, 'time') // asc → desc
      await clickOrderSort(w2, 'time') // desc → none
      const last = lastCall(calls)
      expect('sort' in last).toBe(false)
      expect('dir' in last).toBe(false)
      expect(orderRowIds(w2)).toEqual([2, 1])
      expect(localStorage.getItem(ROW_SORT_STORAGE_KEY)).toBeNull()
      expect(userPreferencesApi.put).not.toHaveBeenCalled()
      w2.unmount()
    })

    it('排序持久化按用户隔离：loginAs(1) 写 :1，用户 2 读不到，切回 1 恢复；不跨设备同步', async () => {
      const o1 = order({ order_id: 1, time: 75600, seq: 1, sort_key: 'k-1' })
      const o2 = order({ order_id: 2, time: 3600, seq: 2, sort_key: 'k-2' })
      vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([o2, o1]))
      setViewerLogin(1)
      const w1 = await mountDashboard()
      await clickOrderSort(w1, 'time')
      expect(orderRowIds(w1)).toEqual([1, 2])
      expect(JSON.parse(localStorage.getItem(`${ROW_SORT_STORAGE_KEY}:1`) ?? '{}')).toEqual({
        'dashboard:orders': { key: 'time', dir: 'asc' },
      })
      expect(localStorage.getItem(ROW_SORT_STORAGE_KEY)).toBeNull()
      expect(userPreferencesApi.put).not.toHaveBeenCalled()
      w1.unmount()

      setViewerLogin(2)
      const w2 = await mountDashboard()
      expect(orderAriaSort(w2, 'time')).toBe('none')
      expect(orderSortIndicator(w2, 'time')).toBe('')
      expect(orderRowIds(w2)).toEqual([2, 1])
      expect(localStorage.getItem(`${ROW_SORT_STORAGE_KEY}:2`)).toBeNull()
      w2.unmount()

      setViewerLogin(1)
      const w3 = await mountDashboard()
      expect(orderAriaSort(w3, 'time')).toBe('ascending')
      expect(orderSortIndicator(w3, 'time')).toBe('▲')
      expect(orderRowIds(w3)).toEqual([1, 2])
      expect(localStorage.getItem(`${ROW_SORT_STORAGE_KEY}:1`)).not.toBeNull()
      w3.unmount()
    })

    it('点击区与列宽手柄分离：点排序按钮不改列宽 / 不启动拖拽；点手柄不改排序状态', async () => {
      vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
        order({ order_id: 1, price: 3500, seq: 1, sort_key: 'k-1' }),
        order({ order_id: 2, price: 3400, seq: 2, sort_key: 'k-2' }),
      ]))
      const w = await mountDashboard()
      const widthBefore = orderHeadWidth(w, 'price')
      await clickOrderSort(w, 'price')
      expect(orderRowIds(w)).toEqual([2, 1])
      expect(orderHeadWidth(w, 'price')).toBe(widthBefore)
      // 点排序按钮没有启动拖拽会话：此后移动鼠标不会改宽
      window.dispatchEvent(new MouseEvent('mousemove', { clientX: 500 }))
      await nextTick()
      expect(orderHeadWidth(w, 'price')).toBe(widthBefore)
      expect(columnStateMap()['dashboard:orders']).toBeUndefined()
      // 手柄 click / mousedown 拖拽：排序状态保持
      const resizer = w.get('[data-test="dashboard-orders-resize-price"]')
      await resizer.trigger('click')
      await nextTick()
      expect(orderAriaSort(w, 'price')).toBe('ascending')
      expect(orderSortIndicator(w, 'price')).toBe('▲')
      resizer.element.dispatchEvent(new MouseEvent('mousedown', { clientX: 100, button: 0, bubbles: true }))
      window.dispatchEvent(new MouseEvent('mousemove', { clientX: 140 }))
      await nextTick()
      expect(orderHeadWidth(w, 'price')).toBe(widthBefore + 40)
      window.dispatchEvent(new MouseEvent('mouseup'))
      await nextTick()
      expect(orderAriaSort(w, 'price')).toBe('ascending')
      expect(orderSortIndicator(w, 'price')).toBe('▲')
      expect(orderRowIds(w)).toEqual([2, 1])
      w.unmount()
    })

    it('排序与列定制互不干扰：排序不写列状态对象 / 不改列顺序与列宽；隐藏排序列行序保留、条目不丢；重新显示恢复指示', async () => {
      const o1 = order({ order_id: 1, price: 3500, seq: 1, sort_key: 'k-1' })
      const o2 = order({ order_id: 2, price: 3400, seq: 2, sort_key: 'k-2' })
      const o3 = order({ order_id: 3, price: 3600, seq: 3, sort_key: 'k-3' })
      vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([o3, o1, o2]))
      const w = await mountDashboard()
      await clickOrderSort(w, 'price')
      expect(orderRowIds(w)).toEqual([2, 1, 3])
      const priceWidthBefore = orderHeadWidth(w, 'price')
      // 排序状态不进列状态对象、不写列状态键（尚未做列定制）
      expect(columnStateMap()['dashboard:orders']).toBeUndefined()
      expect(JSON.parse(localStorage.getItem(ROW_SORT_STORAGE_KEY) ?? '{}')).toEqual({
        'dashboard:orders': { key: 'price', dir: 'asc' },
      })

      // 隐藏当前排序列 price：行序仍按 price 排序、表头不渲染、排序条目保留
      await w.get('[data-test="dashboard-orders-open-column-settings"]').trigger('click')
      await nextTick()
      await bodyDom().get('[data-test="td-column-visible-price"]').trigger('change')
      await nextTick()
      await bodyDom().get('[data-test="td-column-settings-close"]').trigger('click')
      await nextTick()
      expect(w.find('[data-test="dashboard-orders-head-price"]').exists()).toBe(false)
      expect(orderRowIds(w)).toEqual([2, 1, 3])
      expect(JSON.parse(localStorage.getItem(ROW_SORT_STORAGE_KEY) ?? '{}')).toEqual({
        'dashboard:orders': { key: 'price', dir: 'asc' },
      })
      // 列状态对象只有列定制字段，不含行排序信息
      const columnState = columnStateMap()['dashboard:orders']!
      expect(Object.keys(columnState).sort()).toEqual(['order', 'version', 'visible', 'widths'])
      expect(JSON.stringify(columnState)).not.toContain('"sort"')
      expect(JSON.stringify(columnState)).not.toContain('rowSort')

      // 重新显示 price：aria-sort / 指示器恢复，行序 / 列宽不变
      await w.get('[data-test="dashboard-orders-open-column-settings"]').trigger('click')
      await nextTick()
      await bodyDom().get('[data-test="td-column-visible-price"]').trigger('change')
      await nextTick()
      await bodyDom().get('[data-test="td-column-settings-close"]').trigger('click')
      await nextTick()
      expect(orderAriaSort(w, 'price')).toBe('ascending')
      expect(orderSortIndicator(w, 'price')).toBe('▲')
      expect(orderHeadWidth(w, 'price')).toBe(priceWidthBefore)
      expect(orderRowIds(w)).toEqual([2, 1, 3])
      w.unmount()
    })

    it('隐藏的排序列状态保留（读取时保留），重新显示后恢复排序；排序不改变固定核心列是否可排', async () => {
      localStorage.setItem(TABLE_COLUMN_STATE_STORAGE_KEY, JSON.stringify({
        'dashboard:orders': {
          version: TABLE_COLUMN_STATE_VERSION,
          order: ['source', 'account', 'direction', 'filled', 'price', 'avgPrice', 'time', 'status'],
          visible: ['source', 'account', 'direction', 'filled', 'avgPrice', 'time', 'status'],
          widths: { price: 150 },
        },
      }))
      localStorage.setItem(ROW_SORT_STORAGE_KEY, JSON.stringify({
        'dashboard:orders': { key: 'price', dir: 'desc' },
      }))
      vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
        order({ order_id: 1, instrument_id: 'rb2601', price: 3500, seq: 1, sort_key: 'k-1' }),
        order({ order_id: 2, instrument_id: 'ag2601', price: 3400, seq: 2, sort_key: 'k-2' }),
        order({ order_id: 3, instrument_id: 'cu2601', price: 3600, seq: 3, sort_key: 'k-3' }),
      ]))
      const w = await mountDashboard()
      // price 隐藏但持久化排序仍保留（降序 3600 → 3500 → 3400）
      expect(w.find('[data-test="dashboard-orders-head-price"]').exists()).toBe(false)
      expect(orderRowIds(w)).toEqual([3, 1, 2])
      // 固定核心列「合约」仍可排（核心列不进列设置，但可参与行排序）
      expect(orderAriaSort(w, 'orderContract')).toBe('none')
      await clickOrderSort(w, 'orderContract')
      expect(orderRowIds(w)).toEqual([2, 3, 1]) // ag2601 < cu2601 < rb2601
      expect(orderAriaSort(w, 'orderContract')).toBe('ascending')
      w.unmount()
    })
  })

  it('无行情源时展示在线/总数 0/0', async () => {
    const w = await mountDashboard()
    expect(w.text()).toContain('0/0')
    w.unmount()
  })

  it('行情源在线时在线数/总数随聚合视图更新', async () => {
    const store = useMarketSourcesStore()
    const progress = useProgressStore()
    vi.mocked(marketSourcesApi.list).mockResolvedValue([ctpSource])
    await store.loadSources()
    // 契约 progress: min=0,max=1,current=1 → 登录完成
    progress.progress.dzmd_ctp = { min: 0, max: 1, current: 1 }

    const w = await mountDashboard()
    await w.vm.$nextTick()

    expect(w.text()).toContain('1/1')
    expect(w.text()).toContain('CTP主行情')
    expect(w.text()).toContain('已登录')

    w.unmount()
  })

  // ---- #249：持仓面板接真实数据 ----

  it('持仓面板默认只显示核心列 + 账户列，12 个多空持仓列默认隐藏（#1177 列设置，无「详情」勾选）', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
      position({ instrument_id: 'rb2601', direction: 'Long', volume: 5, seq: 10 }),
      position({ instrument_id: 'rb2601', direction: 'Short', volume: 2, seq: 11 }),
    ]))
    const w = await mountDashboard()

    // 表格里能看到真实合约与净仓（+3 = 多 5 − 空 2）
    expect(w.text()).toContain('rb2601')
    expect(w.text()).toContain('+3')
    // 工具条移除「详情」勾选；列设置入口存在
    const positionTools = w.get('.dashboard-panel--position .dashboard-panel__tools')
    expect(positionTools.find('[data-test="position-detail-toggle"]').exists()).toBe(false)
    expect(positionTools.text()).not.toContain('详情')
    expect(positionTools.find('[data-test="dashboard-positions-open-column-settings"]').exists()).toBe(true)
    // 默认表头 = 核心 4 + 账户 + 操作（admin）；12 个多空列默认隐藏
    expect(w.get('.dashboard-panel--position thead tr').findAll('th').map(th => th.text()))
      .toEqual(['合约代码', '持仓差值', '账户净仓', '策略净仓', '账户', '操作'])
    expect(w.text()).not.toContain('多总')
    expect(w.text()).not.toContain('空冻结')

    w.unmount()
  })

  it('在列设置勾选 12 个多空列后展开，开仓均价与持仓均价分别按 price_decimals 格式化（#1177）', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
      position({
        instrument_id: 'rb2601', direction: 'Long', volume: 5, today_volume: 2, yd_volume: 3,
        frozen_volume: 1, open_price: 3488.26, price: 3512.35, price_decimals: 1, seq: 10,
      }),
      position({
        instrument_id: 'rb2601', direction: 'Short', volume: 2, today_volume: 1, yd_volume: 1,
        frozen_volume: 0, open_price: 3490.6, price: 3500, price_decimals: 0, seq: 11,
      }),
    ]))
    const w = await mountDashboard()

    await openPositionSettings(w)
    await togglePositionColumnsInDialog(POSITION_DETAIL_KEYS)
    await closeColumnSettings()

    for (const header of ['多总', '多今', '多昨', '多冻结', '多开仓均价', '多持仓均价',
      '空总', '空今', '空昨', '空冻结', '空开仓均价', '空持仓均价']) {
      expect(w.text()).toContain(header)
    }
    // 开仓均价与持仓均价分别按各自数值、共用行内 price_decimals 格式化
    const detailCells = w.findAll('td.position-detail-col').map(cell => cell.text())
    expect(detailCells).toEqual([
      '5', '2', '3', '1', '3488.3', '3512.3',
      '2', '1', '1', '0', '3491', '3500',
    ])

    w.unmount()
  })

  it('未知方向的持仓行在净仓列显示「未知」，不显示 0（#367 用户故事 9）', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
      position({ instrument_id: 'rb2601', direction: 'Unknown', volume: 4, seq: 10 }),
    ]))
    const w = await mountDashboard()

    const cell = w.get('[data-test="position-row-net"]')
    expect(cell.text()).toBe('未知')
    // 0 会被读成「已平仓」——正是要消灭的「看起来正常的错误值」。
    expect(cell.text()).not.toBe('0')
    // 不染涨跌色（它不是敞口），并给出可解释的 tooltip。
    expect(cell.classes()).toContain('cell-muted')
    expect(cell.attributes('title')).toContain('未知')

    w.unmount()
  })

  it('勾选「隐藏匹配行」不得隐藏未知方向行（它不是净仓为零）', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
      position({ instrument_id: 'rb2601', direction: 'Unknown', volume: 4, seq: 10 }),
    ]))
    const w = await mountDashboard()
    await w.get('[data-test="position-hide-matched"]').setValue(true)

    // 未知行净仓恒为 0；若被当成「匹配行」隐藏，用户就看不到「这里有读不懂的持仓」。
    expect(w.get('[data-test="position-row-net"]').text()).toBe('未知')

    w.unmount()
  })

  it('未知方向与已知多空并存时净仓照常轧差，但仍标「未知」（未知量不计入；多空持仓列由列设置展示）', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
      position({ instrument_id: 'rb2601', direction: 'Long', volume: 5, seq: 10 }),
      position({ instrument_id: 'rb2601', direction: 'Short', volume: 2, seq: 11 }),
      position({ instrument_id: 'rb2601', direction: 'Unknown', volume: 9, seq: 12 }),
    ]))
    const w = await mountDashboard()

    const cell = w.get('[data-test="position-row-net"]')
    expect(cell.text()).toBe('未知')
    // 多空持仓列仍能看到真实的多空明细（未知行不参与，但也没被丢掉）：
    // 12 列 = 多 6 列 + 空 6 列，首列（多总）= 5、第七列（空总）= 2。
    await openPositionSettings(w)
    await togglePositionColumnsInDialog(POSITION_DETAIL_KEYS)
    await closeColumnSettings()
    const metrics = w.findAll('td.position-detail-col').map(item => item.text())
    expect(metrics[0]).toBe('5')
    expect(metrics[6]).toBe('2')

    w.unmount()
  })

  it('未收到策略评估载荷时两列显示 — 并说明尚未到达；逐策略动态列已移除（#1128 加强）', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
      position({ instrument_id: 'rb2601', volume: 2 }),
    ]))
    const w = await mountDashboard()

    // 策略净仓 / 持仓差值：列位置保留
    expect(w.text()).toContain('策略净仓')
    expect(w.text()).toContain('持仓差值')
    // 面板可见位置（不只是 hover title）给出明确说明（#1128：不再显示过时的「当前无策略归属数据」）
    const note = w.get('.dashboard-panel--position [data-test="position-strategy-note"]')
    expect(note.text()).toBe('策略评估结果尚未到达')
    expect(note.attributes('data-position-eval-state')).toBe('pending')
    // 旧演示 strategyNames 动态列已移除
    for (const name of ['长线', '中线', '短线1号', '短线2号', '多因子一号']) {
      expect(w.get('.dashboard-panel--position').text()).not.toContain(name)
    }
    // 两列显示 —、cell-muted、待评估 tooltip、无预警图标、无涨跌色；不拿账户净仓冒充策略净仓
    const diffCell = w.get('[data-test="position-row-diff"]')
    const strategyCell = w.get('[data-test="position-row-strategy-net"]')
    for (const cell of [diffCell, strategyCell]) {
      expect(cell.text()).toBe('—')
      expect(cell.classes()).toContain('cell-muted')
      expect(cell.attributes('title')).toBe('策略持仓评估结果尚未到达，无法判定是否匹配')
      expect(cell.attributes('title')).not.toContain('当前无策略归属数据')
    }
    expect(diffCell.classes()).not.toContain('diff-pos')
    expect(diffCell.classes()).not.toContain('diff-neg')
    expect(w.find('[data-test="position-row-diff-warning"]').exists()).toBe(false)
    expect(w.get('[data-test="position-row-net"]').text()).toBe('+2')
    // 表头：合约 / 持仓差值 / 账户净仓 / 策略净仓 / 账户 / 操作(admin) = 6
    expect(w.get('.dashboard-panel--position thead tr').findAll('th')).toHaveLength(6)

    w.unmount()
  })

  it('演示横幅 / 演示标签 / 演示策略假数据已移除；无 enabled=true 策略时展示可读空态', async () => {
    const w = await mountDashboard()
    expect(w.find('[data-test="dashboard-demo-banner"]').exists()).toBe(false)
    expect(w.find('[data-test="dashboard-demo-tag"]').exists()).toBe(false)
    expect(w.text()).not.toContain('演示数据')
    for (const stale of ['长线', '中线', '短线1号', '短线2号', '多因子一号', 'ocm_001', 'ddb_nb']) {
      expect(w.text()).not.toContain(stale)
    }
    expect(w.get('[data-test="strategy-empty"]').text()).toBe('暂无应运行策略')
    expect(w.get('[data-test="strategy-aggregate"]').text()).toBe('0/0')
    expect(w.find('[data-test="strategy-footer"]').exists()).toBe(false)
    w.unmount()
  })

  it('策略面板接真实数据：只显示 enabled=true、标题为策略 ID、状态文本标签、崩溃原因可见、只读无启停按钮', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue([
      strategyItem('stg_run', { enabled: true, state: 'Running', message: 'running ok' }),
      strategyItem('stg_crashed', {
        enabled: true, state: 'Crashed', restart_pending: false, message: 'exit_code=1, restart exhausted',
      }),
      strategyItem('stg_restart', {
        enabled: true, state: 'Crashed', restart_pending: true, message: 'exit_code=2, will restart',
      }),
      strategyItem('stg_starting', { enabled: true, state: 'Starting' }),
      strategyItem('stg_exited', { enabled: true, state: 'Stopped' }),
      strategyItem('stg_off', { enabled: false, state: 'Stopped' }),
    ])
    const w = await mountDashboard()
    const panel = w.get('.dashboard-panel--strategy')

    // enabled=false 一律不显示；其余 5 行可见
    expect(panel.findAll('[data-test="strategy-row"]')).toHaveLength(5)
    expect(w.find('[data-strategy-name="stg_off"]').exists()).toBe(false)
    expect(w.find('[data-strategy-name="stg_run"]').exists()).toBe(true)

    // 标题显示策略 ID（不是演示名 / 语言）
    expect(w.get('[data-strategy-name="stg_run"] [data-test="strategy-row-title"]').text()).toBe('stg_run')
    expect(panel.text()).not.toContain('C/C++')
    expect(panel.text()).not.toContain('Python')

    // 状态用 strategyStateDisplay 的文本标签（颜色只是辅助）
    const expectedStates: Array<[string, string, string]> = [
      ['stg_run', strategyStateDisplay('Running', true, false).text, 'running'],
      ['stg_crashed', strategyStateDisplay('Crashed', true, false).text, 'crashed'],
      ['stg_restart', strategyStateDisplay('Crashed', true, true).text, 'restarting'],
      ['stg_starting', strategyStateDisplay('Starting', true, false).text, 'starting'],
      ['stg_exited', strategyStateDisplay('Stopped', true, false).text, 'exited'],
    ]
    for (const [name, text, key] of expectedStates) {
      const tag = w.get(`[data-strategy-name="${name}"] [data-test="strategy-state"]`)
      expect(tag.text()).toBe(text)
      expect(tag.text().length).toBeGreaterThan(0)
      expect(tag.attributes('data-state-key')).toBe(key)
      expect(tag.classes()).toContain('ds-tag')
    }
    expect(w.get('[data-strategy-name="stg_crashed"] [data-test="strategy-state"]').text()).toBe('已崩溃')
    expect(w.get('[data-strategy-name="stg_restart"] [data-test="strategy-state"]').text()).toBe('等待重启（重启中）')
    expect(w.get('[data-strategy-name="stg_crashed"] [data-test="strategy-state"]').classes())
      .toContain('ds-tag--danger')

    // 崩溃原因（item.message）可见；非 Crashed 行不渲染崩溃原因
    expect(w.get('[data-strategy-name="stg_crashed"] [data-test="strategy-crash-message"]').text())
      .toBe('exit_code=1, restart exhausted')
    expect(w.get('[data-strategy-name="stg_restart"] [data-test="strategy-crash-message"]').text())
      .toBe('exit_code=2, will restart')
    expect(w.find('[data-strategy-name="stg_run"] [data-test="strategy-crash-message"]').exists()).toBe(false)

    // 面板只读：无启动/停止/移除按钮
    expect(panel.findAll('button')).toHaveLength(0)
    for (const hook of ['strategy-start-btn', 'strategy-stop-btn', 'strategy-remove-btn']) {
      expect(panel.find(`[data-test="${hook}"]`).exists()).toBe(false)
    }
    expect(w.get('[data-test="strategy-aggregate"]').text()).toBe('1/5')
    expect(w.get('[data-test="strategy-footer"]').text()).toBe('总计: 5 应运行, 1 运行中, 4 未运行')
    w.unmount()
  })

  it('策略行可键盘聚焦：管理员双击与 Enter 调用控制台入口；非管理员看到可见无权限提示且未打开', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue([strategyItem('stg_run')])
    const w = await mountDashboard()
    const rowEl = w.get('[data-test="strategy-row"]')
    expect(rowEl.attributes('tabindex')).toBe('0')

    await rowEl.trigger('dblclick')
    expect(useStrategyConsole().targetStrategyId.value).toBe('stg_run')

    resetStrategyConsoleForTest()
    await rowEl.trigger('keydown', { key: 'Enter' })
    expect(useStrategyConsole().targetStrategyId.value).toBe('stg_run')
    w.unmount()

    // 非管理员：可见无权限提示，不打开控制台，不得静默无反应
    resetStrategyConsoleForTest()
    useAuthStore().user = {
      id: 2,
      username: 'bob',
      display_name: 'Bob',
      email: 'bob@example.com',
      role: 'user',
      status: 'online',
      created_at: '2026-08-01',
    }
    const w2 = await mountDashboard()
    const row2 = w2.get('[data-test="strategy-row"]')
    expect(row2.attributes('tabindex')).toBe('0')

    await row2.trigger('dblclick')
    expect(useStrategyConsole().targetStrategyId.value).toBeNull()
    const denied = w2.get('[data-test="strategy-console-denied"]')
    expect(denied.text()).toBe('无权限打开策略控制台（仅管理员可用）')
    expect(['status', 'alert']).toContain(denied.attributes('role'))

    await row2.trigger('keydown', { key: 'Enter' })
    expect(useStrategyConsole().targetStrategyId.value).toBeNull()
    expect(w2.find('[data-test="strategy-console-denied"]').exists()).toBe(true)
    w2.unmount()
  })

  it('策略面板加载中 / 加载失败态有可读文案；失败态带重试按钮可重拉', async () => {
    vi.mocked(strategiesApi.list).mockImplementation(() => new Promise<StrategyItem[]>(() => {}))
    const w = await mountDashboard()
    const loading = w.get('[data-test="strategy-loading"]')
    expect(loading.text()).toBe('正在加载策略…')
    expect(loading.attributes('role')).toBe('status')
    w.unmount()

    vi.mocked(strategiesApi.list).mockRejectedValue(new Error('boom'))
    const w2 = await mountDashboard()
    const err = w2.get('[data-test="strategy-error"]')
    expect(err.attributes('role')).toBe('alert')
    expect(err.text()).toContain('加载策略列表失败，请重试')
    expect(w2.find('[data-test="strategy-row"]').exists()).toBe(false)
    // #1234：错误块带「重试」按钮（沿用既有 ds-btn 样式），点击调用 store.load() 重拉
    const retry = w2.get('[data-test="strategy-retry-btn"]')
    expect(retry.text()).toBe('重试')
    expect(retry.classes()).toEqual(expect.arrayContaining(['ds-btn', 'ds-btn--secondary', 'ds-btn--sm']))
    const callsBeforeRetry = vi.mocked(strategiesApi.list).mock.calls.length
    vi.mocked(strategiesApi.list).mockResolvedValue([strategyItem('stg_retry', { enabled: true })])
    await retry.trigger('click')
    await flushPromises()
    expect(vi.mocked(strategiesApi.list).mock.calls.length).toBe(callsBeforeRetry + 1)
    expect(w2.find('[data-test="strategy-error"]').exists()).toBe(false)
    expect(w2.find('[data-strategy-name="stg_retry"]').exists()).toBe(true)
    w2.unmount()
  })

  it('WS 快照带策略、列表 REST 失败：镜像策略行照常渲染且不显示列表错误（#1234）', async () => {
    useProcessStore().applyProcessConfig({
      stg_mirror: strategyConfig({ exe: '/data/stg_mirror', enabled: true }),
    })
    vi.mocked(strategiesApi.list).mockRejectedValue(new Error('boom'))
    const w = await mountDashboard()
    // 镜像已标记就绪时 onMounted 可能跳过 load；显式再调一次以真实覆盖 REST 失败路径
    await useStrategiesStore().load()
    await flushPromises()

    const row = w.find('[data-strategy-name="stg_mirror"]')
    expect(row.exists()).toBe(true)
    expect(row.find('[data-test="strategy-row-title"]').text()).toBe('stg_mirror')
    expect(w.find('[data-test="strategy-error"]').exists()).toBe(false)
    expect(w.find('[data-test="strategy-empty"]').exists()).toBe(false)
    w.unmount()
  })

  it('available:false 时展示统一降级提示，不显示 0 冒充数据', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue({ available: false, reason: 'not_found' })
    const w = await mountDashboard()

    const banner = w.find('[data-test="position-degraded-banner"]')
    expect(banner.exists()).toBe(true)
    expect(banner.text()).toContain('交易数据暂不可用')
    // 不出现「暂无持仓」这种假空态
    expect(w.get('[data-test="position-empty"]').text()).toContain('交易数据暂不可用')

    w.unmount()
  })

  it('positions 带 market_reason → 精度轻提示，列表照常（不是降级）', async () => {
    // 契约 rest §2.9.8：行情库不可用只降精度。面板必须同时满足：不出现降级条、
    // 不出现假空态、行照常渲染、只多一条轻提示。
    vi.mocked(tdApi.getPositions).mockResolvedValue(
      positionListResponse([position({ instrument_id: 'rb2601' })], { market_reason: 'not_found' }),
    )
    const w = await mountDashboard()

    expect(w.find('[data-test="position-degraded-banner"]').exists()).toBe(false)
    const hint = w.find('[data-test="position-market-hint"]')
    expect(hint.exists()).toBe(true)
    expect(hint.text()).toContain('行情库尚未建立')
    expect(hint.text()).toContain('价格小数位')
    w.unmount()
  })

  it('成功读到空基线时显示「暂无持仓」空态（与降级区分）', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([]))
    const w = await mountDashboard()

    expect(w.find('[data-test="position-degraded-banner"]').exists()).toBe(false)
    expect(w.get('[data-test="position-empty"]').text()).toBe('暂无持仓')
    w.unmount()
  })

  it('不再渲染「数据日期」列与标题旁日期文案（#792）', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
      position({ instrument_id: 'rb2601', date: '20260807' }),
    ]))
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
      account({ account_id: 'acc_a', date: '20260807' }),
    ]))
    const w = await mountDashboard()

    // 行内日期单元格与面板级日期标签都已删除（数据日期不再是仪表盘展示项）
    expect(w.find('[data-test="position-row-date"]').exists()).toBe(false)
    expect(w.find('[data-test="position-date-label"]').exists()).toBe(false)
    expect(w.find('[data-test="fund-row-date"]').exists()).toBe(false)
    expect(w.find('[data-test="fund-date-label"]').exists()).toBe(false)
    expect(w.get('.dashboard-panel--position').text()).not.toContain('数据日期')
    expect(w.get('.dashboard-panel--fund').text()).not.toContain('数据日期')
    w.unmount()
  })

  it('空态单元格 colspan 与列数一致（资金 9 / 持仓 = 核心 4 + 账户 1 + 操作 1，默认 6；#1177 隐藏列后递减）', async () => {
    const w = await mountDashboard()

    // 资金 9 列（#792 删数据日期；#1121 删操作列）；持仓 #1177：核心 4（合约/差值/净仓/策略净仓）
    // + 可调列（默认仅账户 1）+ 操作列 1（admin）= 6
    expect(w.get('[data-test="fund-empty"]').attributes('colspan')).toBe('9')
    expect(w.get('[data-test="position-empty"]').attributes('colspan')).toBe('6')
    expect(w.get('.dashboard-panel--position thead tr').findAll('th')).toHaveLength(6)
    expect(w.get('.dashboard-panel--fund thead tr').findAll('th')).toHaveLength(9)
    w.unmount()
  })

  it('「隐藏匹配行」勾选框现在有真实语义：隐藏净仓为零的行，聚合数不变公式', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
      position({ instrument_id: 'rb2601', direction: 'Long', volume: 3, seq: 10 }),
      // 多空锁仓 → 净仓 0，属"匹配行"
      position({ instrument_id: 'ag2601', direction: 'Long', volume: 2, seq: 11 }),
      position({ instrument_id: 'ag2601', direction: 'Short', volume: 2, seq: 12 }),
    ]))
    const w = await mountDashboard()

    // 净仓非零 1 行 / 总 2 行
    expect(w.get('[data-test="position-aggregate"]').text()).toBe('1/2')
    expect(w.text()).toContain('ag2601')

    await w.get('[data-test="position-hide-matched"]').setValue(true)

    // 净仓为零的行被隐藏；聚合数（匹配/总）不因隐藏而变
    expect(w.text()).not.toContain('ag2601')
    expect(w.text()).toContain('rb2601')
    expect(w.get('[data-test="position-aggregate"]').text()).toBe('1/2')

    w.unmount()
  })

  it('账户筛选选项来自账户全集（在线集合 ∪ 行内账户），不是仅 online_accounts', async () => {
    // ADR 0079 决策 2 起服务端只返回在线账户；行内并集是对信封缺口的防御（基线翻页窗口 /
    // 帧异常）。这里用「信封多一个在线账户、行只覆盖其一」验证筛选选项取的是全集。
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse(
      [position({ account_id: 'acc_a', instrument_id: 'rb2601' })],
      { online_accounts: ['acc_a', 'acc_b'] }))
    const w = await mountDashboard()

    await w.get('[data-test="position-account-filter-trigger"]').trigger('click')

    const filter = w.get('[data-test="position-account-filter"]')
    expect(filter.text()).toContain('acc_a')
    // 无持仓行的在线账户也必须出现在筛选项里（账户全集 = 在线集合 ∪ 行内账户）
    expect(filter.text()).toContain('acc_b')

    w.unmount()
  })

  it('持仓分组与资金行的账户列显示展示名，id 保留在 title（ADR 0056/#470 AC3）', async () => {
    vi.mocked(tdApi.listAccounts).mockResolvedValue({
      available: true,
      accounts: [
        { account_id: 'acc_a', account_name: '主账户', gateway: 'dztd_ctp', enabled: true },
        { account_id: 'acc_offline', account_name: '', gateway: 'dztd_ctp_2', enabled: false },
      ],
    })
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
      position({ account_id: 'acc_a', instrument_id: 'rb2601' }),
    ]))
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
      account(), emptyAccount({ account_id: 'acc_offline' }),
    ]))
    const w = await mountDashboard()

    // 持仓分组行：账户列=展示名、title=id（第 5 列，列序见模板）
    const positionRow = w.get('.dashboard-panel--position tr[data-account-id="acc_a"]')
    const posAccountCell = positionRow.findAll('td')[4]
    expect(posAccountCell.text()).toBe('主账户')
    expect(posAccountCell.attributes('title')).toBe('acc_a')

    // 资金行：同上；无名字的账户回落 id
    const fundCell = fundRow(w, 'acc_a').findAll('td')[0]
    expect(fundCell.text()).toBe('主账户')
    expect(fundCell.attributes('title')).toBe('acc_a')
    expect(fundRow(w, 'acc_offline').findAll('td')[0].text()).toBe('acc_offline')

    w.unmount()
  })

  it('持仓账户筛选面板选项显示展示名（仍按 id 过滤）', async () => {
    vi.mocked(tdApi.listAccounts).mockResolvedValue({
      available: true,
      accounts: [{ account_id: 'acc_a', account_name: '主账户', gateway: 'dztd_ctp', enabled: true }],
    })
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse(
      [position({ account_id: 'acc_a' })], { online_accounts: ['acc_a'] }))
    const w = await mountDashboard()

    await w.get('[data-test="position-account-filter-trigger"]').trigger('click')
    const label = w.get('[data-test="position-account-filter"] .dashboard-pos-filter__label')
    expect(label.text()).toBe('主账户')
    expect(label.attributes('title')).toBe('acc_a')
    expect(w.get('[data-test="position-account-filter"] input[type="checkbox"]').attributes('aria-label'))
      .toBe('筛选持仓账户 主账户')

    w.unmount()
  })

  it('改名经 td_rtn_config 到达后历史行（REST 基线里的持仓/资金行）立刻显示新名字（ADR 0056 决策 9）', async () => {
    vi.mocked(tdApi.listAccounts).mockResolvedValue({
      available: true,
      accounts: [{ account_id: 'acc_a', account_name: '旧名字', gateway: 'dztd_ctp', enabled: true }],
    })
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([position({ account_id: 'acc_a' })]))
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([account()]))
    const w = await mountDashboard()
    expect(w.get('.dashboard-panel--position tr[data-account-id="acc_a"]').findAll('td')[4].text()).toBe('旧名字')
    expect(fundRow(w, 'acc_a').findAll('td')[0].text()).toBe('旧名字')

    // 改名不广播 data_changed、历史行也不会重推：解析层按 id 现查，因此帧到达即全站生效
    useTdAccountsStore().applyTdConfig('dztd_ctp', {
      qry_min_interval_ms: 1100,
      accounts: [{ account_id: 'acc_a', account_name: '新名字', enabled: true, ext: { broker_id: '9999', password: '****' } }],
      ext: {},
    })
    await flushPromises()

    expect(w.get('.dashboard-panel--position tr[data-account-id="acc_a"]').findAll('td')[4].text()).toBe('新名字')
    expect(fundRow(w, 'acc_a').findAll('td')[0].text()).toBe('新名字')

    w.unmount()
  })

  it('不出现真实券商名与真实合约代码', async () => {
    const w = await mountDashboard()
    const text = w.text()
    const realWorldValues = [
      '华鑫期货', '山金期货',
      'rb2510', 'hc2510', 'i2509', 'j2509', 'JM2510', 'rb2511', 'hc2511', 'i2510',
      'i2609', 'hc2501', 'j2601',
    ]
    for (const real of realWorldValues) {
      expect(text).not.toContain(real)
    }
    w.unmount()
  })

  it('聚合数与展示行自洽（全部面板来自真实数据；策略只计 enabled=true）', async () => {
    vi.mocked(strategiesApi.list).mockResolvedValue([
      strategyItem('stg_run', { enabled: true, state: 'Running' }),
      strategyItem('stg_crashed', { enabled: true, state: 'Crashed' }),
      strategyItem('stg_off', { enabled: false, state: 'Stopped' }),
    ])
    const w = await mountDashboard()
    // 持仓：空基线 → 0/0（不再是写死的演示行数）
    expect(w.get('[data-test="position-aggregate"]').text()).toBe('0/0')
    // 资金：空基线 → 在线 0 / 已登记 0
    expect(w.get('[data-test="fund-aggregate"]').text()).toBe('0/0')
    // 委托：空基线 → 0/0（#523 起接真实数据，不再是写死的 2/7）
    expect(w.get('[data-test="orders-aggregate"]').text()).toBe('0/0 笔')
    // 策略：只显示 enabled=true（2 个），运行中 1 个 → 1/2；enabled=false 不显示也不计入
    expect(w.get('[data-test="strategy-aggregate"]').text()).toBe('1/2')
    expect(w.get('[data-test="strategy-footer"]').text()).toBe('总计: 2 应运行, 1 运行中, 1 未运行')
    expect(w.find('[data-strategy-name="stg_off"]').exists()).toBe(false)
    w.unmount()
  })

  // ---- #523：委托面板接真实数据 ----

  it('委托面板显示真实委托行，字段按契约格式化', async () => {
    // store 按 sort_key 字符串**降序**插入（新行在前）：给两个不同的 sort_key
    vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
      order({ order_id: 1, instrument_id: 'rb2601', direction: 'Long', status: 'AllTraded',
        price: 3500, volume: 10, volume_traded: 10, avg_price: 3501.5, time: 36_000,
        sort_key: '002' }),
      order({ order_id: 2, instrument_id: 'ag2602', direction: 'Short', status: 'NotTraded',
        price: 7850.5, volume: 5, volume_traded: 0, avg_price: null, time: 45_005,
        sort_key: '001' }),
    ]))
    const w = await mountDashboard()
    const rows = w.findAll('.dashboard-panel--orders tbody tr')
    expect(rows).toHaveLength(2)

    // sort_key 降序 → 002 在前
    const first = rows[0].text()
    expect(first).toContain('rb2601')
    // 方向文案取自单源 tdDirectionText（#792：Long → 「买」，与交易数据页同字）
    expect(rows[0].findAll('td')[3].text()).toBe('买')
    expect(first).toContain('10/10')
    expect(first).toContain('3500.0')      // price.toFixed(price_decimals=1)
    expect(first).toContain('3501.5')      // avg_price.toFixed(avg_price_decimals=1)
    expect(first).toContain('10:00:00')    // 36000 秒 → HH:MM:SS
    expect(first).toContain('全部成交')

    const second = rows[1].text()
    expect(second).toContain('ag2602')
    expect(rows[1].findAll('td')[3].text()).toBe('卖')
    expect(second).toContain('0/5')
    expect(second).toContain('7850.5')
    expect(second).toContain('—')          // avg_price null → 占位，不显示 0
    expect(second).toContain('12:30:05')
    expect(second).toContain('未成交')
    w.unmount()
  })

  it('委托状态文案取自契约单源（tdOrderStatusText），本视图不另建映射', async () => {
    // #539 B1：旧实现在视图里自建 status→文案映射，Submitting 显示「未成交」、Rejected 显示
    // 「废单」，与「交易数据」页共用的 `tdOrderStatusText`（「提交中」/「已拒绝」）冲突。
    // 这里把两个最容易分叉的枚举单独钉住，并断言与单源同字——新增枚举时本用例会先红。
    vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
      order({ order_id: 1, status: 'Submitting', sort_key: '002' }),
      order({ order_id: 2, status: 'Rejected', sort_key: '001' }),
    ]))
    const w = await mountDashboard()
    const rows = w.findAll('.dashboard-panel--orders tbody tr')
    expect(rows).toHaveLength(2)
    expect(rows[0].text()).toContain(tdOrderStatusText('Submitting'))
    expect(rows[0].text()).toContain('提交中')
    expect(rows[0].text()).not.toContain('未成交')
    expect(rows[1].text()).toContain(tdOrderStatusText('Rejected'))
    expect(rows[1].text()).toContain('已拒绝')
    expect(rows[1].text()).not.toContain('废单')
    // 视觉词汇（行类）仍由本视图负责：Rejected 行仍要整行标红
    expect(rows[1].classes()).toContain('order-row--rejected')
    w.unmount()
  })

  it('委托状态 6 类映射到既有视觉词汇（成交/部分/未成交/撤单/部分成交后撤销/已拒绝）', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
      order({ order_id: 1, status: 'AllTraded', volume_traded: 10, sort_key: '006' }),
      order({ order_id: 2, status: 'PartTraded', volume_traded: 3, sort_key: '005' }),
      order({ order_id: 3, status: 'NotTraded', sort_key: '004' }),
      order({ order_id: 4, status: 'Cancelled', sort_key: '003' }),
      // #581：父单部分成交后全部撤销（终态）——必须有显式视觉分支，不得落进 default 的 pending
      order({ order_id: 6, status: 'PartTradedCancelled', volume_traded: 2, sort_key: '002' }),
      order({ order_id: 5, status: 'Rejected', sort_key: '001' }),
    ]))
    const w = await mountDashboard()
    // sort_key 降序 → 顺序与上表一致；文案一律来自 tdOrderStatusText（#539 B1）
    const rows = w.findAll('.dashboard-panel--orders tbody tr')
    expect(rows[0].text()).toContain('全部成交')
    expect(rows[1].text()).toContain('部分成交')
    expect(rows[2].text()).toContain('未成交')
    expect(rows[3].text()).toContain('已撤单')
    expect(rows[3].classes()).toContain('order-row--cancelled')
    expect(rows[4].text()).toContain('部分成交后撤销')
    // 终态视觉与 Cancelled 同族：整行文字色下沉，且**不是** pending 图标
    expect(rows[4].classes()).toContain('order-row--cancelled')
    expect(rows[4].find('.order-status-icon--cancelled').exists()).toBe(true)
    expect(rows[4].find('.order-status-icon--pending').exists()).toBe(false)
    expect(rows[5].text()).toContain('已拒绝')
    expect(rows[5].classes()).toContain('order-row--rejected')
    w.unmount()
  })

  // ---- #792：委托方向文案 / 语义色与交易数据页共用同一份映射 ----

  it('委托方向：Long 红买 / Short 绿卖 / Net 显示「净」/ Unknown 显示「未知」', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
      order({ order_id: 1, direction: 'Long', sort_key: '004' }),
      order({ order_id: 2, direction: 'Short', sort_key: '003' }),
      order({ order_id: 3, direction: 'Net', sort_key: '002' }),
      order({ order_id: 4, direction: 'Unknown', sort_key: '001' }),
    ]))
    const w = await mountDashboard()

    const rows = w.findAll('[data-test="dashboard-order-row"]')
    expect(rows).toHaveLength(4)
    // sort_key 降序 → Long, Short, Net, Unknown；方向列 = 第 4 列（索引 3）
    const directionCell = (index: number) => rows[index].findAll('td')[3]
    expect(directionCell(0).text()).toBe('买')
    expect(directionCell(0).classes()).toContain('trade-buy')
    expect(directionCell(1).text()).toBe('卖')
    expect(directionCell(1).classes()).toContain('trade-sell')
    // Net / Unknown 不再显示占位「—」：有自己的一等文案（契约 rest §2.9.3 枚举）
    expect(directionCell(2).text()).toBe('净')
    expect(directionCell(2).classes()).toContain('cell-muted')
    expect(directionCell(2).classes()).not.toContain('trade-buy')
    expect(directionCell(2).classes()).not.toContain('trade-sell')
    expect(directionCell(3).text()).toBe('未知')
    expect(directionCell(3).classes()).toContain('cell-muted')
    expect(directionCell(3).classes()).not.toContain('trade-buy')
    expect(directionCell(3).classes()).not.toContain('trade-sell')
    w.unmount()
  })

  it('委托面板空态显示「暂无委托」，不显示假数据', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([]))
    const w = await mountDashboard()
    expect(w.find('[data-test="orders-empty"]').exists()).toBe(true)
    expect(w.find('[data-test="orders-empty"]').text()).toContain('暂无委托')
    // 演示标签已全部移除（#1007 起策略面板也已接真实数据）
    const orderPanel = w.get('.dashboard-panel--orders')
    expect(orderPanel.find('[data-test="dashboard-demo-tag"]').exists()).toBe(false)
    w.unmount()
  })

  // #530 M2：委托面板与持仓/资金共用 tdPanelState——降级/未知不得显示成「暂无委托」。
  it('委托降级（available:false）显示降级提示，不把「无法确认」说成「暂无委托」', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue({ available: false, reason: 'not_found' })
    const w = await mountDashboard()
    expect(w.find('[data-test="orders-degraded-banner"]').exists()).toBe(true)
    const empty = w.get('[data-test="orders-empty"]').text()
    expect(empty).toContain('交易数据暂不可用')
    expect(empty).not.toContain('暂无委托')
    w.unmount()
  })

  it('委托基线可用但账户全集为空 → 「委托未知」+ 未知提示条（不得说暂无委托）', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([], { online_accounts: [] }))
    const w = await mountDashboard()
    expect(w.get('[data-test="orders-empty"]').text()).toContain('委托未知')
    expect(w.find('[data-test="orders-unknown-banner"]').exists()).toBe(true)
    w.unmount()
  })

  it('委托基线成功后再刷新失败 → 「加载失败」+ 错误行（不显示暂无委托）', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([]))
    const w = await mountDashboard()
    expect(w.find('[data-test="orders-error"]').exists()).toBe(false)

    // initialized=true 后失败：error 态优先于 empty（五态互斥）
    const store = useTdOrdersStore()
    vi.mocked(tdApi.getOrders).mockRejectedValue(new Error('boom'))
    await store.resetAndReload()
    await flushPromises()

    expect(w.find('[data-test="orders-error"]').exists()).toBe(true)
    expect(w.get('[data-test="orders-empty"]').text()).toContain('加载失败')
    expect(w.get('[data-test="orders-empty"]').text()).not.toContain('暂无委托')
    w.unmount()
  })

  it('仅挂单过滤 + 委托降级 → 显示降级文案而不是「无挂单」', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
      order({ order_id: 1, status: 'AllTraded', volume_traded: 10, sort_key: '001' }),
    ]))
    const w = await mountDashboard()
    // 过滤后无挂单行，但数据面是「降级」而非「确实没有挂单」
    await w.get('.dashboard-panel--orders input[type="checkbox"]').setValue(true)
    vi.mocked(tdApi.getOrders).mockResolvedValue({ available: false, reason: 'not_found' })
    await useTdOrdersStore().resetAndReload()
    await flushPromises()

    const empty = w.get('[data-test="orders-empty"]').text()
    expect(empty).toContain('交易数据暂不可用')
    expect(empty).not.toContain('无挂单')
    w.unmount()
  })

  // ===== 双击撤单（#556；与「交易数据」页委托 tab 行为一致）=====

  it('双击委托行打开撤单对话框，显示该单完整信息', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
      order({ order_id: 42, instrument_id: 'rb2601', status: 'NotTraded' }),
    ]))
    const w = await mountDashboard()

    await w.get('.dashboard-panel--orders tbody tr').trigger('dblclick')
    await flushPromises()

    const dialog = bodyDom().find('[role="dialog"]')
    expect(dialog.exists()).toBe(true)
    expect(dialog.text()).toContain('rb2601')
    expect(dialog.text()).toContain('42')
    expect(bodyDom().find('[data-test="cancel-order-submit"]').exists()).toBe(true)
    w.unmount()
  })

  it('键盘等效：委托行可聚焦，按 Enter 与双击一致', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
      order({ order_id: 42 }),
    ]))
    const w = await mountDashboard()

    const rowEl = w.get('.dashboard-panel--orders tbody tr')
    expect(rowEl.attributes('tabindex')).toBe('0')

    // #1077：真实 Chromium 下 Modal 打开后焦点陷阱把焦点移到关闭按钮；不阻止 keydown 的
    // 默认动作时，浏览器会把同一次 Enter 作用到新焦点按钮上，对话框闪开即关。
    const event = new KeyboardEvent('keydown', { key: 'Enter', bubbles: true, cancelable: true })
    rowEl.element.dispatchEvent(event)
    await flushPromises()

    expect(event.defaultPrevented).toBe(true)
    expect(bodyDom().find('[role="dialog"]').exists()).toBe(true)
    w.unmount()
  })

  it('委托行 Enter 的 prevent 只作用于行自身（行内撤单按钮的默认动作不被阻止，#1077）', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([order({ order_id: 42 })]))
    const w = await mountDashboard()

    const entry = w.get('[data-test="dashboard-order-cancel-entry"]')
    const event = new KeyboardEvent('keydown', { key: 'Enter', bubbles: true, cancelable: true })
    entry.element.dispatchEvent(event)
    await flushPromises()

    expect(event.defaultPrevented).toBe(false)
    expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)
    w.unmount()
  })

  it('行内另有可发现的撤单入口（双击不可键盘化）', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([order({ order_id: 42 })]))
    const w = await mountDashboard()

    const entry = w.find('[data-test="dashboard-order-cancel-entry"]')
    expect(entry.exists()).toBe(true)
    expect(entry.element.tagName).toBe('BUTTON')

    await entry.trigger('click')
    await flushPromises()
    expect(bodyDom().find('[role="dialog"]').exists()).toBe(true)
    w.unmount()
  })

  it.each(['AllTraded', 'Cancelled', 'Rejected', 'PartTradedCancelled'] as const)(
    '%s（终态）不给撤单入口：无按钮 / 无 tabindex / 无 title / 双击与 Enter 都不打开对话框（#788）',
    async (status) => {
      vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
        order({ order_id: 42, status, volume_traded: 10 }),
      ]))
      const w = await mountDashboard()

      const rowEl = w.get('.dashboard-panel--orders tbody tr')
      expect(w.find('[data-test="dashboard-order-cancel-entry"]').exists()).toBe(false)
      expect(rowEl.attributes('tabindex')).toBeUndefined()
      expect(rowEl.attributes('title')).toBeUndefined()

      await rowEl.trigger('dblclick')
      await flushPromises()
      expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)

      await rowEl.trigger('keydown', { key: 'Enter' })
      await flushPromises()
      expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)
      w.unmount()
    },
  )

  it('Unknown 仍给入口并打开对话框：展示不可撤原因、不给撤单按钮（#788）', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
      order({ order_id: 42, status: 'Unknown' }),
    ]))
    const w = await mountDashboard()

    const rowEl = w.get('.dashboard-panel--orders tbody tr')
    // Unknown = 「读不懂状态」而非「已结束」：入口与键盘路径都要在
    expect(w.find('[data-test="dashboard-order-cancel-entry"]').exists()).toBe(true)
    expect(rowEl.attributes('tabindex')).toBe('0')
    expect(rowEl.attributes('title')).toContain('撤单')

    await rowEl.trigger('dblclick')
    await flushPromises()

    expect(bodyDom().find('[role="dialog"]').exists()).toBe(true)
    // 不可撤：没有提交按钮，但必须有 blocked 原因（不是灰按钮/空窗口）
    expect(bodyDom().find('[data-test="cancel-order-submit"]').exists()).toBe(false)
    const blocked = bodyDom().find('[data-test="cancel-order-blocked"]')
    expect(blocked.exists()).toBe(true)
    expect(blocked.text()).toContain('状态未知')
    expect(blocked.text()).toContain('不可撤单')
    w.unmount()
  })

  it('外部单与本地单一视同仁（#788）：/external 挂单有撤单入口且可打开', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
      order({ order_id: 42, status: 'NotTraded', strategy_id: '/external' }),
    ]))
    const w = await mountDashboard()

    const entry = w.find('[data-test="dashboard-order-cancel-entry"]')
    expect(entry.exists()).toBe(true)
    await entry.trigger('click')
    await flushPromises()

    expect(bodyDom().find('[role="dialog"]').exists()).toBe(true)
    expect(bodyDom().find('[data-test="cancel-order-submit"]').exists()).toBe(true)
    w.unmount()
  })

  it('混合表逐行判定：终态行无入口，非终态（含 Unknown）行有入口', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
      order({ order_id: 1, instrument_id: 'rb2601', status: 'AllTraded', volume_traded: 10, sort_key: '005' }),
      order({ order_id: 2, instrument_id: 'ag2602', status: 'Unknown', sort_key: '004' }),
      order({ order_id: 3, instrument_id: 'cu2603', status: 'PartTraded', volume_traded: 1, sort_key: '003' }),
      order({ order_id: 4, instrument_id: 'au2604', status: 'Cancelled', sort_key: '002' }),
      order({ order_id: 5, instrument_id: 'zn2605', status: 'NotTraded', sort_key: '001' }),
    ]))
    const w = await mountDashboard()

    const rows = w.findAll('[data-test="dashboard-order-row"]')
    expect(rows).toHaveLength(5)
    // sort_key 降序 → 1(AllTraded), 2(Unknown), 3(PartTraded), 4(Cancelled), 5(NotTraded)
    expect(rows.map(row => row.findAll('[data-test="dashboard-order-cancel-entry"]').length))
      .toEqual([0, 1, 1, 0, 1])
    expect(rows.map(row => row.attributes('tabindex')))
      .toEqual([undefined, '0', '0', undefined, '0'])

    // 双击终态行不打开；双击可打开行才打开
    await rows[0].trigger('dblclick')
    await flushPromises()
    expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)

    await rows[1].trigger('dblclick')
    await flushPromises()
    expect(bodyDom().find('[role="dialog"]').exists()).toBe(true)
    w.unmount()
  })

  it('普通用户（非 admin）双击委托行不打开撤单对话框', async () => {
    // 本用例临时降级角色：结束后立即复原，避免后续用例依赖用例顺序
    localStorage.setItem('user_info', JSON.stringify({ role: 'user', username: 'op' }))
    useAuthStore().restoreUser()
    try {
      vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([order({ order_id: 42 })]))
      const w = await mountDashboard()

      const rowEl = w.get('.dashboard-panel--orders tbody tr')
      expect(rowEl.attributes('tabindex')).toBeUndefined()
      expect(w.find('[data-test="dashboard-order-cancel-entry"]').exists()).toBe(false)

      await rowEl.trigger('dblclick')
      await flushPromises()
      expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)
      w.unmount()
    } finally {
      localStorage.setItem('user_info', JSON.stringify({ role: 'admin', username: 'admin' }))
      useAuthStore().restoreUser()
    }
  })

  it('「仅挂单」复选框过滤到未成交/部分成交', async () => {
    vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
      order({ order_id: 1, status: 'AllTraded', volume_traded: 10, sort_key: '004' }),
      order({ order_id: 2, status: 'PartTraded', volume_traded: 3, sort_key: '003' }),
      // #581：终态「部分成交后撤销」已无未成交余量，**不得**被「仅挂单」当成挂单留下
      order({ order_id: 4, status: 'PartTradedCancelled', volume_traded: 2, sort_key: '002' }),
      order({ order_id: 3, status: 'NotTraded', sort_key: '001' }),
    ]))
    const w = await mountDashboard()
    expect(w.findAll('.dashboard-panel--orders tbody tr')).toHaveLength(4)

    const checkbox = w.get('.dashboard-panel--orders input[type="checkbox"]')
    await checkbox.setValue(true)
    const rows = w.findAll('.dashboard-panel--orders tbody tr')
    expect(rows).toHaveLength(2)  // PartTraded + NotTraded（sort_key 降序：003 在 001 前）
    expect(rows[0].text()).toContain('部分成交')
    expect(rows[0].text()).not.toContain('部分成交后撤销')
    expect(rows[1].text()).toContain('未成交')
    w.unmount()
  })

  // ---- #250：资金面板接真实数据 ----

  it('资金面板表头为契约资金字段，金额按 2 位小数 + 千分位格式化', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
      account({
        account_id: 'acc_a',
        balance: 1_234_567.89,
        available: 850_000,
        frozen: 0,
        margin: 150_000,
        commission: 12.5,
        withdraw_quota: 800_000,
        deposit: 50_000,
        withdraw: 1234.5,
      }),
    ]))
    // 状态列读 tdAccounts 行镜像：acc_a 已登录（progress 到 max）
    seedTdAccountStatus('acc_a', { min: 0, max: 10, current: 10 })
    const w = await mountDashboard()

    for (const header of ['账户', '状态', '权益', '可用', '冻结', '保证金', '手续费', '可取', '出入金']) {
      expect(w.text()).toContain(header)
    }

    const row = fundRow(w, 'acc_a')
    const cells = row.findAll('td').map(td => td.text())
    // 列序：账户 | 状态 | 权益 | 可用 | 冻结 | 保证金 | 手续费 | 可取 | 出入金
    // （#792 删数据日期；#1121 删操作列与行内刷新入口）
    expect(w.get('.dashboard-panel--fund thead tr').findAll('th').map(th => th.text())).toEqual([
      '账户', '状态', '权益', '可用', '冻结', '保证金', '手续费', '可取', '出入金',
    ])
    // 状态列 = StatusIndicator（#509）：徽章文案取自 `.ds-status__text`（单元格 text 会把
    // 隐藏的进度文案也算进来，不能直接断言整格 text）
    const status = row.findAll('td')[1].find('[data-test="fund-status"]')
    expect(status.classes()).toContain('ds-status--done')
    expect(status.find('.ds-status__text').text()).toBe('已登录')
    expect(cells).toHaveLength(9)
    expect(cells.slice(2)).toEqual([
      '1,234,567.89',
      '850,000.00',
      '0.00',
      '150,000.00',
      '12.50',
      '800,000.00',
      '入 +50,000.00 / 出 -1,234.50',
    ])

    w.unmount()
  })

  it('状态列 = 登录态（已登录/未启动），界面不再出现「在线/离线」；日期标签已删除（#792）', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse(
      [
        account({ account_id: 'acc_a', date: '20260808' }),
        account({ account_id: 'acc_offline', date: '20260807', seq: 11 }),
      ],
      { online_accounts: ['acc_a'] }))
    // 只有 acc_a 有进度镜像 → 已登录；acc_offline 没有行镜像 → 「未启动」（无数据 ≠ 未登录）
    seedTdAccountStatus('acc_a', { min: 0, max: 10, current: 10 })
    const w = await mountDashboard()

    const online = fundRow(w, 'acc_a').find('[data-test="fund-status"]')
    expect(online.classes()).toContain('ds-status--done')
    expect(online.find('.ds-status__text').text()).toBe('已登录')
    const noData = fundRow(w, 'acc_offline').find('[data-test="fund-status"]')
    expect(noData.classes()).toContain('ds-status--idle')
    expect(noData.find('.ds-status__text').text()).toBe('未启动')
    // 「在线/离线」这层状态词不再出现在行 / 状态列（它与登录态是同一件事的两种说法，#509）；
    // 标题行「刷新全部在线账户」是 #1121 的批量刷新入口文案（契约固定），不是行状态标记。
    const fundPanel = w.get('.dashboard-panel--fund')
    expect(fundPanel.get('[data-test="fund-refresh-all"]').text()).toContain('刷新全部在线账户')
    const rowText = w.findAll('.dashboard-panel tbody td').map(cell => cell.text()).join(' ')
    expect(rowText).not.toContain('在线')
    expect(rowText).not.toContain('离线')
    expect(w.text()).not.toContain('离线')
    // #792：面板级日期标签与行内日期列已删除
    expect(w.find('[data-test="fund-date-label"]').exists()).toBe(false)
    expect(w.find('[data-test="fund-row-date"]').exists()).toBe(false)

    w.unmount()
  })

  it('资金行失败态（五个登录链失败态）显示 ds-status--failed，不把失败说成「未登录」', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse(
      [account({ account_id: 'acc_a' })],
      { online_accounts: [] }))
    vi.mocked(tdApi.listAccounts).mockResolvedValue({
      available: true,
      accounts: [{ account_id: 'acc_a', account_name: '', gateway: 'dztd_ctp', enabled: true }],
    })
    // 失败态停在中间值（ADR 0059）：进度数值只会说「进行中」，失败结论来自细状态（五个失败态）
    useTdAccountsStore().applyTdStatus('acc_a', {
      account_id: 'acc_a',
      state: 'LoginFailed',
      date: '',
      login_time: '',
      progress_desc: '登录失败',
      progress_min: 0,
      progress_max: 10,
      progress_current: 5,
      last_error: { code: 'login_rejected', message: '', error_id: 3, timestamp: 1_700_000_000 },
      settlement_unconfirmed: false,
      ext: {},
    })
    useProgressStore().applyProgress('acc_a', { min: 0, max: 10, current: 5, desc: '登录失败' })

    const w = await mountDashboard()

    const status = fundRow(w, 'acc_a').find('[data-test="fund-status"]')
    expect(status.classes()).toContain('ds-status--failed')
    expect(status.find('.ds-status__text').text()).toBe('失败')

    w.unmount()
  })

  it('资金行状态列显示「结算单未确认」降级标记（#790）', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse(
      [account({ account_id: 'acc_a' })],
      { online_accounts: ['acc_a'] }))
    seedTdAccountStatus('acc_a', { min: 0, max: 10, current: 10 }, { settlementUnconfirmed: true })

    const w = await mountDashboard()

    const cell = fundRow(w, 'acc_a').findAll('td')[1]
    const marker = cell.find('[data-test="fund-settlement-unconfirmed"]')
    expect(marker.exists()).toBe(true)
    expect(marker.text()).toBe('结算单未确认')
    // 降级标记与登录态独立：会话仍是「已登录」，只是下单可能被柜台拒绝
    const status = cell.find('[data-test="fund-status"]')
    expect(status.classes()).toContain('ds-status--done')
    expect(status.find('.ds-status__text').text()).toBe('已登录')

    w.unmount()
  })

  it('结算单未确认标记为 false 时资金行不显示（不伪造降级）', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse(
      [account({ account_id: 'acc_a' })],
      { online_accounts: ['acc_a'] }))
    seedTdAccountStatus('acc_a', { min: 0, max: 10, current: 10 }, { settlementUnconfirmed: false })

    const w = await mountDashboard()

    const row = fundRow(w, 'acc_a')
    expect(row.find('[data-test="fund-settlement-unconfirmed"]').exists()).toBe(false)
    expect(row.text()).not.toContain('结算单未确认')

    w.unmount()
  })

  it('has_data:false 的账户整行金额显示占位「—」，不用 0 冒充', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse(
      [emptyAccount({ account_id: 'acc_offline' })],
      { online_accounts: [] }))
    const w = await mountDashboard()

    const row = fundRow(w, 'acc_offline')
    const cells = row.findAll('td').map(td => td.text())
    // 状态列无行镜像 → 「未启动」（不是「离线」行状态词；离线只弱化行样式，#792）
    const status = row.findAll('td')[1].find('[data-test="fund-status"]')
    expect(status.find('.ds-status__text').text()).toBe('未启动')
    // 列序：账户 | 状态 | 权益 | 可用 | 冻结 | 保证金 | 手续费 | 可取 | 出入金
    // （#792 删数据日期；#1121 删操作列，逐行刷新入口移到标题行）
    expect(cells).toHaveLength(9)
    expect(cells.slice(2)).toEqual([
      '—', '—', '—', '—', '—', '—', '入 — / 出 —',
    ])
    // title 说明「该账户无资金记录」
    expect(row.attributes('title')).toBe('该账户无资金记录')

    w.unmount()
  })

  it('资金聚合数为 在线账户/全部账户（状态镜像缺失时回落信封；无记录账户也占一行）', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse(
      [
        account({ account_id: 'acc_a' }),
        account({ account_id: 'acc_b', seq: 11 }),
        emptyAccount({ account_id: 'acc_c' }),
      ],
      { online_accounts: ['acc_a', 'acc_b', 'acc_c'] }))
    const w = await mountDashboard()

    const aggregate = w.get('[data-test="fund-aggregate"]')
    expect(aggregate.text()).toBe('3/3')
    expect(aggregate.attributes('title')).toBe('在线账户/全部账户')
    w.unmount()
  })

  it('资金降级 available:false 时展示统一提示，空态行同样是降级文案', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue({ available: false, reason: 'not_found' })
    const w = await mountDashboard()

    const banner = w.get('[data-test="fund-degraded-banner"]')
    expect(banner.text()).toContain('交易数据暂不可用')
    expect(w.get('[data-test="fund-empty"]').text()).toBe('交易数据暂不可用')

    w.unmount()
  })

  it('资金请求失败：显示错误行与「加载失败」空态，不冒充「暂无资金数据」', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockRejectedValue(new Error('HTTP 500'))
    const w = await mountDashboard()

    expect(w.get('[data-test="fund-error"]').text()).toBe('HTTP 500')
    expect(w.get('[data-test="fund-empty"]').text()).toBe('加载失败')
    expect(w.text()).not.toContain('暂无资金数据')
    expect(w.find('[data-test="fund-degraded-banner"]').exists()).toBe(false)
    w.unmount()
  })

  it('成功读到空资金基线时显示「暂无资金数据」空态（与降级/失败区分）', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([]))
    const w = await mountDashboard()

    expect(w.find('[data-test="fund-degraded-banner"]').exists()).toBe(false)
    expect(w.find('[data-test="fund-error"]').exists()).toBe(false)
    expect(w.get('[data-test="fund-empty"]').text()).toBe('暂无资金数据')
    w.unmount()
  })

  it('资金基线请求在途时显示「加载中...」（未初始化 ≠ 无数据）', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockImplementation(
      () => new Promise<TdTradingAccountsResponse>(() => {}))
    const w = await mountDashboard()

    expect(w.get('[data-test="fund-empty"]').text()).toBe('加载中...')
    w.unmount()
  })

  it('data_changed 重拉在途时显示「加载中...」，不把刷新中冒充「暂无资金数据」', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([]))
    const w = await mountDashboard()
    // 已初始化空基线：此刻确为「暂无资金数据」
    expect(w.get('[data-test="fund-empty"]').text()).toBe('暂无资金数据')

    // data_changed 会先清空 rows 再重拉；请求在途期间不得显示「暂无资金数据」
    vi.mocked(tdApi.getTradingAccounts).mockImplementation(
      () => new Promise<TdTradingAccountsResponse>(() => {}))
    void useTdTradingAccountsStore().handleDataChanged('td')
    await w.vm.$nextTick()

    expect(useTdTradingAccountsStore().loading).toBe(true)
    expect(w.get('[data-test="fund-empty"]').text()).toBe('加载中...')
    expect(w.text()).not.toContain('暂无资金数据')

    w.unmount()
  })

  it('data_changed 重拉失败时显示「加载失败」与错误行，不冒充「暂无资金数据」', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([]))
    const w = await mountDashboard()
    expect(w.get('[data-test="fund-empty"]').text()).toBe('暂无资金数据')

    // 重拉（清空后）HTTP 失败：error 非空但 available 仍 true，不得落回「暂无资金数据」
    vi.mocked(tdApi.getTradingAccounts).mockRejectedValue(new Error('HTTP 500'))
    await useTdTradingAccountsStore().handleDataChanged('td')

    expect(w.get('[data-test="fund-empty"]').text()).toBe('加载失败')
    expect(w.get('[data-test="fund-error"]').text()).toBe('HTTP 500')
    expect(w.text()).not.toContain('暂无资金数据')
    w.unmount()
  })

  // ---- #358：无法确认数据时不得渲染成「暂无」（五态互斥）----

  it('无已登记账户（持仓）时渲染「持仓未知」+ 面板级提示条，不渲染「暂无持仓」', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([], { online_accounts: [] }))
    const w = await mountDashboard()

    expect(w.get('[data-test="position-empty"]').text()).toBe('持仓未知')
    const banner = w.get('[data-test="position-unknown-banner"]')
    expect(banner.text()).toContain('持仓未知')
    expect(banner.text()).toContain('交易网关')
    expect(banner.text()).toContain('账户')
    // 假空态与假降级都不得出现
    expect(w.text()).not.toContain('暂无持仓')
    expect(w.find('[data-test="position-degraded-banner"]').exists()).toBe(false)

    w.unmount()
  })

  it('无已登记账户（资金）时渲染「资金未知」+ 面板级提示条，不渲染「暂无资金数据」', async () => {
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([], { online_accounts: [] }))
    const w = await mountDashboard()

    expect(w.get('[data-test="fund-empty"]').text()).toBe('资金未知')
    const banner = w.get('[data-test="fund-unknown-banner"]')
    expect(banner.text()).toContain('资金未知')
    expect(banner.text()).toContain('交易网关')
    expect(w.text()).not.toContain('暂无资金数据')
    expect(w.find('[data-test="fund-degraded-banner"]').exists()).toBe(false)

    w.unmount()
  })

  // ---- #736 / #792 / ADR 0079 决策 1/2 + Amend：仪表盘账户口径 ----
  // 委托维持在线口径（未登录即清空 → 「无在线账户」是确定事实，必须与「账户未知」区分开）；
  // 持仓 / 资金展示仪表盘账户范围（含离线账户），该范围已知时无行 = 正常「暂无」。

  it('全部交易账户离线（注册表非空、online_accounts 为空）→ 只有委托面板「无在线账户」，资金/持仓显示「暂无」（#792）', async () => {
    // 注册表有账户（不是「未配置」），但当前无在线账户（不是「空仓」）
    vi.mocked(tdApi.listAccounts).mockResolvedValue({
      available: true,
      accounts: [{ account_id: 'acc_a', account_name: '', gateway: 'dztd_ctp', enabled: true }],
    })
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([], { online_accounts: [] }))
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([], { online_accounts: [] }))
    vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([], { online_accounts: [] }))
    const w = await mountDashboard()

    // 委托维持在线口径（未登录即清空）：仍是「无在线账户」+ 面板级提示条
    expect(w.get('[data-test="orders-empty"]').text()).toBe('无在线账户')
    const orderBanner = w.get('[data-test="orders-no-online-banner"]')
    expect(orderBanner.text()).toContain('全部交易账户均未在线')
    expect(orderBanner.text()).toContain('实时委托')

    // #792：资金/持仓展示仪表盘账户范围（含离线账户）的快照；该范围已知但无行 = 正常「暂无」，
    // 不再产生「无在线账户」态与提示条（有离线快照时也应显示行）
    expect(w.get('[data-test="position-empty"]').text()).toBe('暂无持仓')
    expect(w.get('[data-test="fund-empty"]').text()).toBe('暂无资金数据')
    expect(w.find('[data-test="position-no-online-banner"]').exists()).toBe(false)
    expect(w.find('[data-test="fund-no-online-banner"]').exists()).toBe(false)

    // 不是「账户未知」（注册表已知）
    expect(w.find('[data-test="position-unknown-banner"]').exists()).toBe(false)
    expect(w.find('[data-test="fund-unknown-banner"]').exists()).toBe(false)
    expect(w.find('[data-test="orders-unknown-banner"]').exists()).toBe(false)
    // 委托是「无在线账户」而不是「暂无委托」
    expect(w.text()).not.toContain('暂无委托')

    w.unmount()
  })

  it('有在线账户但无数据行 → 三面板「暂无…」（账户无数据），不是「无在线账户」', async () => {
    vi.mocked(tdApi.listAccounts).mockResolvedValue({
      available: true,
      accounts: [{ account_id: 'acc_a', account_name: '', gateway: 'dztd_ctp', enabled: true }],
    })
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([], { online_accounts: ['acc_a'] }))
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([], { online_accounts: ['acc_a'] }))
    vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([], { online_accounts: ['acc_a'] }))
    const w = await mountDashboard()

    expect(w.get('[data-test="position-empty"]').text()).toBe('暂无持仓')
    expect(w.get('[data-test="fund-empty"]').text()).toBe('暂无资金数据')
    expect(w.get('[data-test="orders-empty"]').text()).toBe('暂无委托')
    expect(w.find('[data-test="position-no-online-banner"]').exists()).toBe(false)
    expect(w.find('[data-test="fund-no-online-banner"]').exists()).toBe(false)
    expect(w.find('[data-test="orders-no-online-banner"]').exists()).toBe(false)

    w.unmount()
  })

  it('资金/持仓面板展示离线账户行：离线行弱化、在线行不弱化，且不新增状态标记文案（#792）', async () => {
    // 仪表盘账户范围 = 注册表里的 acc_a（在线）+ acc_b（已断开，仍有最后快照）
    vi.mocked(tdApi.listAccounts).mockResolvedValue({
      available: true,
      accounts: [
        { account_id: 'acc_a', account_name: '', gateway: 'dztd_ctp', enabled: true },
        { account_id: 'acc_b', account_name: '', gateway: 'dztd_ctp', enabled: true },
      ],
    })
    // 信封 online_accounts 只含 acc_a（Ready 集合）；acc_b 有快照行但离线
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
      position({ account_id: 'acc_a', instrument_id: 'rb2601' }),
      position({ account_id: 'acc_b', instrument_id: 'ag2602' }),
    ], { online_accounts: ['acc_a'] }))
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
      account({ account_id: 'acc_a' }),
      account({ account_id: 'acc_b', seq: 11 }),
    ], { online_accounts: ['acc_a'] }))
    // 状态镜像：acc_a Ready、acc_b 已断开（状态帧是实时判据，信封只在缺失时兜底）
    applyTdAccountState('acc_a', 'Ready')
    applyTdAccountState('acc_b', 'Disconnected')

    const w = await mountDashboard()

    // 持仓：离线账户的行仍在（不清行），只加弱化类
    const positionRowA = w.get('.dashboard-panel--position tr[data-account-id="acc_a"]')
    const positionRowB = w.get('.dashboard-panel--position tr[data-account-id="acc_b"]')
    expect(positionRowB.classes()).toContain('dashboard-row--offline')
    expect(positionRowA.classes()).not.toContain('dashboard-row--offline')

    // 资金：同上
    expect(fundRow(w, 'acc_b').classes()).toContain('dashboard-row--offline')
    expect(fundRow(w, 'acc_a').classes()).not.toContain('dashboard-row--offline')

    // AC：不新增任何状态文案/徽章——行文本不出现「离线」这类新标记
    expect(w.text()).not.toContain('离线')
    expect(fundRow(w, 'acc_b').text()).not.toContain('未在线')

    // 聚合数 = 在线（Ready）行数 / 全部行数
    expect(w.get('[data-test="fund-aggregate"]').text()).toBe('1/2')
    // 行内刷新入口已删除（#1121）：刷新入口在标题行，只对在线（Ready）账户发起（契约 webui-ws §5 第 15 条）
    expect(w.find('[data-test="fund-refresh"]').exists()).toBe(false)
    const refreshAll = w.get('[data-test="fund-refresh-all"]')
    expect(refreshAll.attributes('disabled')).toBeUndefined()
    expect(refreshAll.attributes('title')).toBe('刷新全部在线账户资金')

    w.unmount()
  })

  it('在线判据状态优先：信封仍含账户但状态帧已离开 Ready → 行弱化且刷新禁用（#792）', async () => {
    vi.mocked(tdApi.listAccounts).mockResolvedValue({
      available: true,
      accounts: [{ account_id: 'acc_a', account_name: '', gateway: 'dztd_ctp', enabled: true }],
    })
    // REST 基线（信封）尚未刷新：仍含 acc_a；但状态帧已断开 —— 判据必须听状态帧
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse(
      [account({ account_id: 'acc_a' })], { online_accounts: ['acc_a'] }))
    applyTdAccountState('acc_a', 'Disconnected')

    const w = await mountDashboard()

    expect(fundRow(w, 'acc_a').classes()).toContain('dashboard-row--offline')
    expect(fundRow(w, 'acc_a').find('[data-test="fund-refresh"]').exists()).toBe(false)
    // 无 Ready 账户 → 标题行批量刷新禁用并给出原因
    const refreshAll = w.get('[data-test="fund-refresh-all"]')
    expect(refreshAll.attributes('disabled')).toBeDefined()
    expect(refreshAll.attributes('title')).toBe('没有在线的可刷新账户')
    expect(w.get('[data-test="fund-aggregate"]').text()).toBe('0/1')

    w.unmount()
  })

  it('无注册表账户且无在线账户 → 三面板保持既有「未知」态，不是「无在线账户」', async () => {
    // beforeEach 已把注册表 mock 成空：账户集合未知（不是「都离线」）
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([], { online_accounts: [] }))
    vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([], { online_accounts: [] }))
    vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([], { online_accounts: [] }))
    const w = await mountDashboard()

    expect(w.get('[data-test="position-empty"]').text()).toBe('持仓未知')
    expect(w.get('[data-test="fund-empty"]').text()).toBe('资金未知')
    expect(w.get('[data-test="orders-empty"]').text()).toBe('委托未知')
    expect(w.find('[data-test="position-unknown-banner"]').exists()).toBe(true)
    expect(w.find('[data-test="fund-unknown-banner"]').exists()).toBe(true)
    expect(w.find('[data-test="orders-unknown-banner"]').exists()).toBe(true)
    expect(w.find('[data-test="position-no-online-banner"]').exists()).toBe(false)
    expect(w.find('[data-test="fund-no-online-banner"]').exists()).toBe(false)
    expect(w.find('[data-test="orders-no-online-banner"]').exists()).toBe(false)

    w.unmount()
  })

  it('持仓请求失败时渲染「加载失败」，不渲染「暂无持仓」（initialized 置 true）', async () => {
    vi.mocked(tdApi.getPositions).mockRejectedValue(new Error('HTTP 500'))
    const w = await mountDashboard()

    expect(w.get('[data-test="position-empty"]').text()).toBe('加载失败')
    expect(w.text()).not.toContain('暂无持仓')
    expect(w.find('[data-test="position-unknown-banner"]').exists()).toBe(false)

    w.unmount()
  })

  it('持仓首次加载在途时渲染「加载中...」，不渲染空白 tbody 或「暂无持仓」', async () => {
    vi.mocked(tdApi.getPositions).mockImplementation(
      () => new Promise<never>(() => {}))
    const w = await mountDashboard()

    // 原先 `v-if="!loading"` 让加载态分支成为死代码：tbody 完全空白
    expect(w.get('[data-test="position-empty"]').text()).toBe('加载中...')
    expect(w.text()).not.toContain('暂无持仓')

    w.unmount()
  })

  it('已知账户但无持仓行时仍显示「暂无持仓」（online_accounts 非空即视为已知账户）', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([], { online_accounts: ['acc_a'] }))
    const w = await mountDashboard()

    expect(w.get('[data-test="position-empty"]').text()).toBe('暂无持仓')
    expect(w.find('[data-test="position-unknown-banner"]').exists()).toBe(false)

    w.unmount()
  })

  it('0/0 聚合数不使用成功色，有持仓组时才应用 positive 修饰', async () => {
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([], { online_accounts: ['acc_a'] }))
    const w = await mountDashboard()

    const aggregate = w.get('[data-test="position-aggregate"]')
    expect(aggregate.text()).toBe('0/0')
    expect(aggregate.classes()).not.toContain('dashboard-panel__aggregate--positive')

    // 有持仓组时恢复成功色（原口径不变）
    vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
      position({ instrument_id: 'rb2601', volume: 2 }),
    ]))
    await useTdPositionsStore().resetAndReload()
    await w.vm.$nextTick()

    expect(w.get('[data-test="position-aggregate"]').classes())
      .toContain('dashboard-panel__aggregate--positive')

    w.unmount()
  })

  // ===== #1121：持仓表按内容定宽 + 资金标题行批量刷新 =====
  //
  // 持仓表追加 `dashboard-panel__table--content`（取消 min-width:100% 撑满，规则文本见
  // dashboardScope.spec.ts）；资金面板标题行「刷新全部在线账户」逐个调用单账户刷新端点
  // （契约 rest §2.9.11 / 契约 webui-ws §5 第 15 条），离线账户跳过、每账户 pending 沿用 store。
  describe('#1121 持仓表按内容定宽与资金标题行批量刷新', () => {
    /** 两在线 + 一离线：acc_a / acc_b Ready，acc_offline 断开（状态帧优先于信封） */
    function seedBatchAccounts(): void {
      vi.mocked(tdApi.listAccounts).mockResolvedValue({
        available: true,
        accounts: [
          { account_id: 'acc_a', account_name: '', gateway: 'dztd_ctp', enabled: true },
          { account_id: 'acc_b', account_name: '', gateway: 'dztd_ctp', enabled: true },
          { account_id: 'acc_offline', account_name: '', gateway: 'dztd_ctp', enabled: true },
        ],
      })
      vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
        account({ account_id: 'acc_a' }),
        account({ account_id: 'acc_b' }),
        account({ account_id: 'acc_offline' }),
      ], { online_accounts: ['acc_a', 'acc_b'] }))
      applyTdAccountState('acc_a', 'Ready')
      applyTdAccountState('acc_b', 'Ready')
      applyTdAccountState('acc_offline', 'Disconnected')
    }

    it('一次点击只对 Ready 账户各调一次单账户刷新端点（不调 refresh_all）；离线跳过、每账户独立 pending', async () => {
      seedBatchAccounts()
      vi.mocked(tdApi.refreshTradingAccount).mockResolvedValue({ ok: true })
      const w = await mountDashboard()

      const button = w.get('[data-test="fund-refresh-all"]')
      expect(button.text()).toContain('刷新全部在线账户')
      expect(button.attributes('disabled')).toBeUndefined()
      expect(button.attributes('data-pending')).toBeUndefined()
      expect(button.attributes('title')).toBe('刷新全部在线账户资金')

      await button.trigger('click')
      await flushPromises()

      // 逐个调用单账户刷新端点（契约 rest §2.9.11 按账户入口），不调 refresh_all
      expect(tdApi.refreshTradingAccount).toHaveBeenCalledTimes(2)
      expect(tdApi.refreshTradingAccount).toHaveBeenCalledWith('acc_a')
      expect(tdApi.refreshTradingAccount).toHaveBeenCalledWith('acc_b')
      expect(tdApi.refreshTradingAccount).not.toHaveBeenCalledWith('acc_offline')
      expect(tdApi.refreshAllTradingAccounts).not.toHaveBeenCalled()
      const store = useTdTradingAccountsStore()
      expect(store.refreshPending.acc_a).toBe(true)
      expect(store.refreshPending.acc_b).toBe(true)
      expect(store.refreshPending.acc_offline).toBeFalsy()
      w.unmount()
    })

    it('pending 等待态与防重复：任一账户 pending 时标题按钮禁用 + 等待态；同账户新 seq 清完后恢复', async () => {
      seedBatchAccounts()
      vi.mocked(tdApi.refreshTradingAccount).mockResolvedValue({ ok: true })
      const w = await mountDashboard()

      await w.get('[data-test="fund-refresh-all"]').trigger('click')
      await flushPromises()

      let button = w.get('[data-test="fund-refresh-all"]')
      expect(button.attributes('data-pending')).toBe('true')
      expect(button.attributes('disabled')).toBeDefined()
      expect(button.attributes('title')).toBe('刷新中…')

      // 等待态中再次点击不增加请求
      await button.trigger('click')
      await flushPromises()
      expect(tdApi.refreshTradingAccount).toHaveBeenCalledTimes(2)

      const store = useTdTradingAccountsStore()
      // 只清掉一个账户仍保持 pending（任一账户在途即等待态）
      store.applyTradingAccountEvent(account({ account_id: 'acc_a', seq: 11 }))
      await w.vm.$nextTick()
      button = w.get('[data-test="fund-refresh-all"]')
      expect(button.attributes('data-pending')).toBe('true')
      expect(button.attributes('disabled')).toBeDefined()
      expect(button.attributes('title')).toBe('刷新中…')

      // 两个都清掉 → 恢复可用、无 data-pending、title 恢复
      store.applyTradingAccountEvent(account({ account_id: 'acc_b', seq: 11 }))
      await w.vm.$nextTick()
      button = w.get('[data-test="fund-refresh-all"]')
      expect(button.attributes('data-pending')).toBeUndefined()
      expect(button.attributes('disabled')).toBeUndefined()
      expect(button.attributes('title')).toBe('刷新全部在线账户资金')
      w.unmount()
    })

    it('无可用账户（0 行 / 全离线）：标题按钮禁用并给 title，点击不发起任何请求', async () => {
      // 空基线（0 行）
      const w0 = await mountDashboard()
      const button0 = w0.get('[data-test="fund-refresh-all"]')
      expect(button0.attributes('disabled')).toBeDefined()
      expect(button0.attributes('title')).toBe('没有在线的可刷新账户')
      await button0.trigger('click')
      await flushPromises()
      expect(tdApi.refreshTradingAccount).not.toHaveBeenCalled()
      w0.unmount()

      // 全离线：账户行存在但无一 Ready
      vi.mocked(tdApi.listAccounts).mockResolvedValue({
        available: true,
        accounts: [{ account_id: 'acc_offline', account_name: '', gateway: 'dztd_ctp', enabled: true }],
      })
      vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse(
        [account({ account_id: 'acc_offline' })], { online_accounts: [] }))
      applyTdAccountState('acc_offline', 'Disconnected')
      const w1 = await mountDashboard()
      const button1 = w1.get('[data-test="fund-refresh-all"]')
      expect(button1.attributes('disabled')).toBeDefined()
      expect(button1.attributes('title')).toBe('没有在线的可刷新账户')
      await button1.trigger('click')
      await flushPromises()
      expect(tdApi.refreshTradingAccount).not.toHaveBeenCalled()
      w1.unmount()
    })

    it('请求失败：pending 清零、按钮恢复可用，错误提示沿用既有 toast', async () => {
      vi.mocked(tdApi.listAccounts).mockResolvedValue({
        available: true,
        accounts: [
          { account_id: 'acc_a', account_name: '', gateway: 'dztd_ctp', enabled: true },
          { account_id: 'acc_b', account_name: '', gateway: 'dztd_ctp', enabled: true },
        ],
      })
      vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([
        account({ account_id: 'acc_a' }),
        account({ account_id: 'acc_b' }),
      ], { online_accounts: ['acc_a', 'acc_b'] }))
      applyTdAccountState('acc_a', 'Ready')
      applyTdAccountState('acc_b', 'Ready')
      vi.mocked(tdApi.refreshTradingAccount).mockRejectedValue(new Error('boom'))
      const w = await mountDashboard()

      await w.get('[data-test="fund-refresh-all"]').trigger('click')
      await flushPromises()

      const store = useTdTradingAccountsStore()
      expect(store.refreshPending.acc_a).toBeFalsy()
      expect(store.refreshPending.acc_b).toBeFalsy()
      const button = w.get('[data-test="fund-refresh-all"]')
      expect(button.attributes('disabled')).toBeUndefined()
      expect(button.attributes('data-pending')).toBeUndefined()
      expect(button.attributes('title')).toBe('刷新全部在线账户资金')
      expect(useToastStore().items.some(item => item.message === 'boom')).toBe(true)
      w.unmount()
    })

    it('持仓表带按内容定宽修饰类；资金 / 委托表尺寸类不变；核心列与可调列均有共享手柄、操作 th 无手柄、无占位列', async () => {
      const w = await mountDashboard()

      const positionTable = w.get('.dashboard-panel--position table')
      expect(positionTable.classes()).toContain('ds-table')
      expect(positionTable.classes()).toContain('ds-table--dense')
      expect(positionTable.classes()).toContain('dashboard-panel__table')
      expect(positionTable.classes()).toContain('dashboard-panel__table--content')

      const fundTable = w.get('.dashboard-panel--fund table')
      expect(fundTable.classes()).toContain('dashboard-panel__table')
      expect(fundTable.classes()).not.toContain('dashboard-panel__table--content')
      expect(fundTable.classes()).not.toContain('dashboard-panel__table--stretch')

      const orderTable = w.get('.dashboard-panel--orders table')
      expect(orderTable.classes()).toContain('dashboard-panel__table--stretch')
      expect(orderTable.classes()).not.toContain('dashboard-panel__table--content')

      // admin 下持仓表默认表头精确顺序（核心 4 列 + 账户 + 操作；#1177 多空列默认隐藏）
      const headers = w.get('.dashboard-panel--position thead tr').findAll('th').map(th => th.text())
      expect(headers).toEqual(['合约代码', '持仓差值', '账户净仓', '策略净仓', '账户', '操作'])

      // #1231：持仓表固定核心 4 列 + 可调列都带共享手柄（默认 4 核心 + 账户 = 5），操作 th 无手柄；
      // #1369：可排数据列的表头有且仅有一个共享排序按钮（原生 button.ds-sort-header），
      // 操作列仍无按钮 / 输入框（无占位列）
      for (const th of w.findAll('.dashboard-panel--position thead th')) {
        const anchored = th.classes().includes('dashboard-panel__th')
        if (anchored) {
          const buttons = th.findAll('button, input')
          expect(buttons).toHaveLength(1)
          expect(buttons[0]!.classes()).toContain('ds-sort-header')
        } else {
          expect(th.findAll('button, input')).toHaveLength(0)
        }
        expect(th.findAll('.ds-col-resizer')).toHaveLength(anchored ? 1 : 0)
      }
      const positionPanel = w.get('.dashboard-panel--position')
      expect(positionPanel.findAll('.ds-col-resizer')).toHaveLength(5)
      w.unmount()
    })

    it('非 admin：持仓表头为前 5 列、空态 colspan=5；资金标题行批量刷新仍渲染', async () => {
      setRole('user')
      const w = await mountDashboard()

      const headers = w.get('.dashboard-panel--position thead tr').findAll('th').map(th => th.text())
      expect(headers).toEqual(['合约代码', '持仓差值', '账户净仓', '策略净仓', '账户'])
      expect(w.get('[data-test="position-empty"]').attributes('colspan')).toBe('5')
      expect(w.find('[data-test="position-order-entry"]').exists()).toBe(false)
      // 资金标题行批量刷新不按 admin 角色隐藏（契约 rest §2.9.11：任意已认证用户）
      expect(w.find('[data-test="fund-refresh-all"]').exists()).toBe(true)
      w.unmount()
    })
  })

  // ===== 持仓行 → 下单板（#554）=====
  //
  // 仪表盘是「快速平仓」的入口：双击 / 选中后 Enter / 行内「下单」按钮三条路径都只
  // **预填**一张平仓单，不提交（票面：双击只把表单填好）。真正的表单行为由
  // `OrderTicketPanel.spec.ts` 覆盖，这里断言的是「入口把正确的草稿交给下单板」。

  describe('持仓行 → 下单板（#554）', () => {
    /** 期望的平仓预填草稿（与纯函数同口径，便于逐字段核对交接结果） */
    function prefillOf(
      instrumentId: string,
      direction: 'Long' | 'Short',
      effect: 'Open' | 'Close',
      volume: string,
    ) {
      return {
        account_id: 'acc_a',
        instrument_id: instrumentId,
        direction,
        position_effect: effect,
        price: '',
        volume,
        strategy_id: '/manual',
      }
    }

    it('非 admin 没有行内下单入口，双击也不打开下单板（#549 user story 41）', async () => {
      setRole('user')
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([position()]))
      const w = await mountDashboard()
      expect(w.find('[data-test="position-order-entry"]').exists()).toBe(false)

      await w.get('[data-test="position-row"]').trigger('dblclick')
      const ticket = useOrderTicket()
      expect(ticket.isOpen.value).toBe(false)
      expect(ticket.prefill.value).toBeNull()
      w.unmount()
    })

    it('admin 双击多仓行：方向取净仓反向、手数取绝对值、开平为平仓、价格留空', async () => {
      setRole('admin')
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([position({ volume: 3 })]))
      const w = await mountDashboard()

      await w.get('[data-test="position-row"]').trigger('dblclick')

      const ticket = useOrderTicket()
      expect(ticket.isOpen.value).toBe(true)
      expect(ticket.prefill.value).toEqual(prefillOf('rb2601', 'Short', 'Close', '3'))
      w.unmount()
    })

    it('admin 双击空仓（多空锁仓轧差为 0）行：退化为新建单（买 1 手开仓）', async () => {
      setRole('admin')
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
        position({ direction: 'Long', volume: 2 }),
        position({ direction: 'Short', volume: 2, seq: 11 }),
      ]))
      const w = await mountDashboard()
      // 两行轧差后是一行（面板口径按 (账户, 合约) 分组），净仓 0
      const row = w.get('[data-test="position-row"]')
      expect(row.attributes('data-account-id')).toBe('acc_a')

      await row.trigger('dblclick')
      expect(useOrderTicket().prefill.value).toEqual(prefillOf('rb2601', 'Long', 'Open', '1'))
      w.unmount()
    })

    it('admin 选中行按 Enter 与双击等效（双击不可键盘化）', async () => {
      setRole('admin')
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([position({ volume: 2 })]))
      const w = await mountDashboard()
      const row = w.get('[data-test="position-row"]')
      // 行本身可获得焦点（tabindex=0），这是 Enter 路径的前提
      expect(row.attributes('tabindex')).toBe('0')

      await row.trigger('keydown', { key: 'Enter' })
      expect(useOrderTicket().prefill.value).toEqual(prefillOf('rb2601', 'Short', 'Close', '2'))
      w.unmount()
    })

    it('admin 行内「下单」按钮是可发现入口，点击等同双击', async () => {
      setRole('admin')
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([position({ volume: 5 })]))
      const w = await mountDashboard()
      const entry = w.get('[data-test="position-order-entry"]')
      expect(entry.text()).toBe('下单')

      await entry.trigger('click')
      expect(useOrderTicket().isOpen.value).toBe(true)
      expect(useOrderTicket().prefill.value).toEqual(prefillOf('rb2601', 'Short', 'Close', '5'))
      w.unmount()
    })
  })

  // ===== #1128：策略净仓 / 持仓差值真数据与策略单边合成行 =====
  //
  // 数据来源 = `system_alerts.positions`（契约 webui-ws §2.6 / §5 第 25 条）；行集合 =
  // 实际持仓分组 ∪ 评估条目；仅策略单边（无实际分组）生成合成行。前端只渲染、不重算。
  describe('#1128 策略净仓 / 持仓差值真数据与策略单边合成行', () => {
    type DashboardWrapper = Awaited<ReturnType<typeof mountDashboard>>

    function positionRowEls(w: DashboardWrapper) {
      return w.findAll('.dashboard-panel--position [data-test="position-row"]')
    }

    function rowOf(w: DashboardWrapper, accountId: string, instrumentId: string) {
      const row = positionRowEls(w).find(
        item => item.attributes('data-account-id') === accountId
          && item.findAll('td')[0].text() === instrumentId,
      )
      if (!row) throw new Error(`position row not found: ${accountId}|${instrumentId}`)
      return row
    }

    function rowKeys(w: DashboardWrapper): string[] {
      return positionRowEls(w).map(
        item => `${item.attributes('data-account-id')}|${item.findAll('td')[0].text()}`,
      )
    }

    it('实际持仓行消费真实评估条目：策略净仓 / 差值 / 涨跌色 / 预警图标 / 标题 / 就绪附注', async () => {
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
        position({ instrument_id: 'rb2601', direction: 'Long', volume: 2, seq: 10 }),
        position({ instrument_id: 'ag2601', direction: 'Short', volume: 3, seq: 11 }),
      ]))
      setAlertsPayload({
        positions: [
          alertsEntry({
            account_id: 'acc_a', instrument_id: 'rb2601', actual_net: 2, strategy_net: 5,
            position_diff: 3, status: 'mismatched',
          }),
          alertsEntry({
            account_id: 'acc_a', instrument_id: 'ag2601', actual_net: -3, strategy_net: -6,
            position_diff: -3, status: 'mismatched',
          }),
        ],
      })
      const w = await mountDashboard()

      const note = w.get('.dashboard-panel--position [data-test="position-strategy-note"]')
      expect(note.text()).toBe('策略净仓来自后台评估')
      expect(note.attributes('data-position-eval-state')).toBe('ready')

      const rbRow = rowOf(w, 'acc_a', 'rb2601')
      expect(rbRow.attributes('data-position-kind')).toBe('actual')
      const rbStrategy = rbRow.get('[data-test="position-row-strategy-net"]')
      expect(rbStrategy.text()).toBe('+5')
      expect(rbStrategy.classes()).not.toContain('cell-muted')
      expect(rbStrategy.attributes('title')).toBe('策略净仓（所有策略上报净手数之和，多正空负）')
      const rbDiff = rbRow.get('[data-test="position-row-diff"]')
      expect(rbDiff.text()).toBe('+3')
      expect(rbDiff.classes()).toContain('diff-pos')
      expect(rbDiff.classes()).not.toContain('position-diff-warning')
      expect(rbDiff.attributes('title')).toBe('策略净仓 − 账户净仓 = +3（正=需买、负=需卖）')
      const rbWarning = rbDiff.get('[data-test="position-row-diff-warning"]')
      expect(rbWarning.classes()).toContain('position-diff-warning-icon')
      expect(rbWarning.find('.icon').exists()).toBe(true)
      const rbNet = rbRow.get('[data-test="position-row-net"]')
      expect(rbNet.text()).toBe('+2')
      expect(rbNet.classes()).toContain('diff-pos')
      // 列顺序与表头不变：合约 / 差值 / 账户净仓 / 策略净仓 / 账户 / 操作
      expect(rbRow.findAll('td').map(cell => cell.text())).toEqual([
        'rb2601', '+3', '+2', '+5', 'acc_a', '下单',
      ])

      const agRow = rowOf(w, 'acc_a', 'ag2601')
      expect(agRow.get('[data-test="position-row-strategy-net"]').text()).toBe('-6')
      const agDiff = agRow.get('[data-test="position-row-diff"]')
      expect(agDiff.text()).toBe('-3')
      expect(agDiff.classes()).toContain('diff-neg')
      expect(agDiff.classes()).not.toContain('diff-pos')
      expect(agDiff.attributes('title')).toBe('策略净仓 − 账户净仓 = -3（正=需买、负=需卖）')
      expect(agDiff.find('[data-test="position-row-diff-warning"]').exists()).toBe(true)
      w.unmount()
    })

    it('策略单边合成行：并集、账户名映射、账户净仓 0、详情 12 格 —、admin 操作列 — 无按钮、不可聚焦且双击/Enter 不打开下单板', async () => {
      vi.mocked(tdApi.listAccounts).mockResolvedValue({
        available: true,
        accounts: [
          { account_id: 'acc_a', account_name: '主账户', gateway: 'dztd_ctp', enabled: true },
          { account_id: 'acc_b', account_name: '副账户', gateway: 'dztd_ctp', enabled: true },
        ],
      })
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
        position({ account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Long', volume: 2, seq: 10 }),
      ], { online_accounts: ['acc_a', 'acc_b'] }))
      setAlertsPayload({
        positions: [
          alertsEntry({ account_id: 'acc_a', instrument_id: 'rb2601', actual_net: 2, strategy_net: 2, position_diff: 0, status: 'matched' }),
          alertsEntry({ account_id: 'acc_b', instrument_id: 'ag2601', actual_net: 0, strategy_net: 0, position_diff: 0, status: 'matched' }),
          alertsEntry({ account_id: 'acc_b', instrument_id: 'cu2601', actual_net: 0, strategy_net: 4, position_diff: 4, status: 'mismatched' }),
        ],
      })
      const w = await mountDashboard()

      // 并集按 (账户, 合约) 排序：rb2601 实际行 + ag2601/cu2601 合成行
      expect(rowKeys(w)).toEqual(['acc_a|rb2601', 'acc_b|ag2601', 'acc_b|cu2601'])
      expect(positionRowEls(w).map(item => item.attributes('data-position-kind')))
        .toEqual(['actual', 'synthetic', 'synthetic'])

      // 合成匹配行（多策略净 0 且无实际分组）：账户净仓 / 策略净仓 / 差值都是 0、无标记
      const matchedSynthetic = rowOf(w, 'acc_b', 'ag2601')
      expect(matchedSynthetic.get('[data-test="position-row-strategy-net"]').text()).toBe('0')
      const matchedDiff = matchedSynthetic.get('[data-test="position-row-diff"]')
      expect(matchedDiff.text()).toBe('0')
      expect(matchedDiff.classes()).not.toContain('diff-pos')
      expect(matchedDiff.classes()).not.toContain('diff-neg')
      expect(matchedSynthetic.find('[data-test="position-row-diff-warning"]').exists()).toBe(false)
      expect(matchedSynthetic.get('[data-test="position-row-net"]').text()).toBe('0')

      const synthetic = rowOf(w, 'acc_b', 'cu2601')
      expect(synthetic.attributes('data-position-kind')).toBe('synthetic')
      const cells = synthetic.findAll('td')
      // 列顺序：合约 / 差值 / 账户净仓 / 策略净仓 / 账户 / 操作
      expect(cells[0].text()).toBe('cu2601')
      expect(cells[1].text()).toBe('+4')
      expect(cells[1].classes()).toContain('diff-pos')
      expect(cells[1].find('[data-test="position-row-diff-warning"]').exists()).toBe(true)
      expect(cells[2].text()).toBe('0')
      expect(cells[2].classes()).not.toContain('diff-pos')
      expect(cells[3].text()).toBe('+4')
      // 账户列沿用既有展示名映射，title 保留 account_id
      expect(cells[4].text()).toBe('副账户')
      expect(cells[4].attributes('title')).toBe('acc_b')

      // 合成行不可聚焦、无行 title、双击 / Enter 不打开下单板
      expect(synthetic.attributes('tabindex')).toBeUndefined()
      expect(synthetic.attributes('title')).toBeUndefined()
      await synthetic.trigger('dblclick')
      await synthetic.trigger('keydown', { key: 'Enter' })
      expect(useOrderTicket().isOpen.value).toBe(false)
      expect(useOrderTicket().prefill.value).toBeNull()

      // admin 操作列：合成行渲染空态 —、无「下单」按钮；实际行按钮保留
      const opCell = synthetic.get('td.dashboard-panel__op-col')
      expect(opCell.text()).toBe('—')
      expect(opCell.find('button').exists()).toBe(false)
      expect(opCell.find('[data-test="position-order-entry"]').exists()).toBe(false)
      expect(rowOf(w, 'acc_a', 'rb2601').find('[data-test="position-order-entry"]').exists()).toBe(true)

      // #1177 列设置勾选 12 个多空列：合成行 12 格全部 —（cell-muted）；实际行仍是真实明细；
      // 表头 6 + 12 列 = 18
      await openPositionSettings(w)
      await togglePositionColumnsInDialog(POSITION_DETAIL_KEYS)
      expect(w.get('.dashboard-panel--position thead tr').findAll('th')).toHaveLength(18)
      const syntheticAfterDetail = rowOf(w, 'acc_b', 'cu2601')
      const detailCells = syntheticAfterDetail.findAll('td.position-detail-col')
      expect(detailCells).toHaveLength(12)
      for (const cell of detailCells) {
        expect(cell.text()).toBe('—')
        expect(cell.classes()).toContain('cell-muted')
      }
      expect(syntheticAfterDetail.findAll('td')).toHaveLength(18)
      const actualDetails = rowOf(w, 'acc_a', 'rb2601').findAll('td.position-detail-col')
      expect(actualDetails).toHaveLength(12)
      expect(actualDetails[0].text()).toBe('2')
      for (const cell of actualDetails) expect(cell.classes()).not.toContain('cell-muted')

      await togglePositionColumnsInDialog(POSITION_DETAIL_KEYS)
      expect(w.get('.dashboard-panel--position thead tr').findAll('th')).toHaveLength(6)
      expect(rowOf(w, 'acc_b', 'cu2601').findAll('td')).toHaveLength(6)
      await closeColumnSettings()
      w.unmount()
    })

    it('并集行按 (账户, 合约) 升序稳定排序（不是输入顺序）', async () => {
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
        position({ account_id: 'acc_b', instrument_id: 'rb2601', direction: 'Long', volume: 1, seq: 10 }),
        position({ account_id: 'acc_a', instrument_id: 'zn2601', direction: 'Long', volume: 1, seq: 11 }),
      ]))
      setAlertsPayload({
        positions: [
          alertsEntry({ account_id: 'acc_b', instrument_id: 'rb2601', actual_net: 1, strategy_net: 1, position_diff: 0, status: 'matched' }),
          alertsEntry({ account_id: 'acc_a', instrument_id: 'zn2601', actual_net: 1, strategy_net: 1, position_diff: 0, status: 'matched' }),
          alertsEntry({ account_id: 'acc_b', instrument_id: 'ag2601', actual_net: 0, strategy_net: 0, position_diff: 0, status: 'matched' }),
          alertsEntry({ account_id: 'acc_a', instrument_id: 'rb2601', actual_net: 0, strategy_net: 0, position_diff: 0, status: 'matched' }),
        ],
      })
      const w = await mountDashboard()

      expect(rowKeys(w)).toEqual([
        'acc_a|rb2601', 'acc_a|zn2601', 'acc_b|ag2601', 'acc_b|rb2601',
      ])
      expect(positionRowEls(w).map(item => item.attributes('data-position-kind')))
        .toEqual(['synthetic', 'actual', 'synthetic', 'actual'])
      w.unmount()
    })

    it('账户筛选同时作用于合成行：实际行不过滤、合成行仅保留选中账户；聚合数随之更新', async () => {
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
        position({ account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Long', volume: 2, seq: 10 }),
        position({ account_id: 'acc_b', instrument_id: 'ag2601', direction: 'Short', volume: 1, seq: 11 }),
      ], { online_accounts: ['acc_a', 'acc_b'] }))
      setAlertsPayload({
        positions: [
          alertsEntry({ account_id: 'acc_a', instrument_id: 'rb2601', actual_net: 2, strategy_net: 2, position_diff: 0, status: 'matched' }),
          alertsEntry({ account_id: 'acc_b', instrument_id: 'ag2601', actual_net: -1, strategy_net: -1, position_diff: 0, status: 'matched' }),
          alertsEntry({ account_id: 'acc_a', instrument_id: 'cu2601', actual_net: 0, strategy_net: 0, position_diff: 0, status: 'matched' }),
          alertsEntry({ account_id: 'acc_b', instrument_id: 'zn2601', actual_net: 0, strategy_net: 0, position_diff: 0, status: 'matched' }),
        ],
      })
      const w = await mountDashboard()

      expect(rowKeys(w)).toEqual([
        'acc_a|cu2601', 'acc_a|rb2601', 'acc_b|ag2601', 'acc_b|zn2601',
      ])
      expect(w.get('[data-test="position-aggregate"]').text()).toBe('2/4')

      await w.get('[data-test="position-account-filter-trigger"]').trigger('click')
      await w.get('[data-test="position-account-filter"] input[aria-label="筛选持仓账户 acc_a"]').setValue(false)
      await flushPromises()

      expect(rowKeys(w)).toEqual(['acc_a|rb2601', 'acc_b|ag2601', 'acc_b|zn2601'])
      expect(positionRowEls(w).map(item => item.attributes('data-position-kind')))
        .toEqual(['actual', 'actual', 'synthetic'])
      expect(w.get('[data-test="position-account-filter-trigger"]').text()).toBe('账户 1/2')
      expect(w.get('[data-test="position-aggregate"]').text()).toBe('2/3')
      w.unmount()
    })

    it('首帧渲染后首次切换账户筛选即发带 accounts 的请求并过滤行；再次切换与全选恢复不变', async () => {
      // 服务端按 `accounts` 参数过滤返回（真实接口语义；缺省 = 全部范围内账户）
      vi.mocked(tdApi.getPositions).mockImplementation(async (query = {}) => {
        const all = [
          position({ account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Long', volume: 2, seq: 10 }),
          position({ account_id: 'acc_b', instrument_id: 'ag2601', direction: 'Short', volume: 1, seq: 11 }),
        ]
        const items = query.accounts
          ? all.filter(row => query.accounts!.includes(row.account_id))
          : all
        return positionListResponse(items, { online_accounts: ['acc_a', 'acc_b'] })
      })
      setAlertsPayload({ positions: [] })
      const w = await mountDashboard()

      // 首帧渲染已读筛选状态（label / 复选框 / 合成行过滤都读 computed）
      expect(rowKeys(w)).toEqual(['acc_a|rb2601', 'acc_b|ag2601'])
      expect(w.get('[data-test="position-account-filter-trigger"]').text()).toBe('全部账户（2）')

      // 首次切换：取消 acc_a → 首次请求就必须带 accounts，且行只剩 acc_b
      await w.get('[data-test="position-account-filter-trigger"]').trigger('click')
      await w.get('[data-test="position-account-filter"] input[aria-label="筛选持仓账户 acc_a"]').setValue(false)
      await flushPromises()

      expect(tdApi.getPositions).toHaveBeenLastCalledWith({ limit: 200, accounts: ['acc_b'] })
      expect(rowKeys(w)).toEqual(['acc_b|ag2601'])
      expect(w.get('[data-test="position-account-filter-trigger"]').text()).toBe('账户 1/2')

      // 再次切换：勾回 acc_a（回到全选）→ 省略 accounts
      await w.get('[data-test="position-account-filter"] input[aria-label="筛选持仓账户 acc_a"]').setValue(true)
      await flushPromises()
      expect(tdApi.getPositions).toHaveBeenLastCalledWith({ limit: 200, accounts: undefined })
      expect(rowKeys(w)).toEqual(['acc_a|rb2601', 'acc_b|ag2601'])
      expect(w.get('[data-test="position-account-filter-trigger"]').text()).toBe('全部账户（2）')

      // 再次取消 acc_b → 带新的选中集合重拉（再次切换语义不变）
      await w.get('[data-test="position-account-filter"] input[aria-label="筛选持仓账户 acc_b"]').setValue(false)
      await flushPromises()
      expect(tdApi.getPositions).toHaveBeenLastCalledWith({ limit: 200, accounts: ['acc_a'] })
      expect(rowKeys(w)).toEqual(['acc_a|rb2601'])
      expect(w.get('[data-test="position-account-filter-trigger"]').text()).toBe('账户 1/2')

      // 全选恢复：省略 accounts，全部行回来
      await w.get('.dashboard-pos-filter__all').trigger('click')
      await flushPromises()
      expect(tdApi.getPositions).toHaveBeenLastCalledWith({ limit: 200, accounts: undefined })
      expect(rowKeys(w)).toEqual(['acc_a|rb2601', 'acc_b|ag2601'])
      expect(w.get('[data-test="position-account-filter-trigger"]').text()).toBe('全部账户（2）')
      w.unmount()
    })

    it('positions_ready=false：即使防御性带 positions 也全部 —、不生成合成行、不宣称匹配', async () => {
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
        position({ instrument_id: 'rb2601', direction: 'Long', volume: 2, seq: 10 }),
      ]))
      setAlertsPayload({
        positions_ready: false,
        positions_reason: 'td_unavailable',
        positions: [
          alertsEntry({ account_id: 'acc_a', instrument_id: 'rb2601', actual_net: 2, strategy_net: 2, position_diff: 0, status: 'matched' }),
          alertsEntry({ account_id: 'acc_b', instrument_id: 'ag2601', actual_net: 0, strategy_net: 0, position_diff: 0, status: 'matched' }),
        ],
      })
      const w = await mountDashboard()

      const panel = w.get('.dashboard-panel--position')
      expect(panel.findAll('[data-test="position-row"]')).toHaveLength(1)
      const row = rowOf(w, 'acc_a', 'rb2601')
      for (const testId of ['position-row-strategy-net', 'position-row-diff']) {
        const cell = row.get(`[data-test="${testId}"]`)
        expect(cell.text()).toBe('—')
        expect(cell.classes()).toContain('cell-muted')
        expect(cell.attributes('title')).toBe('持仓评估数据未就绪，无法判定是否匹配')
      }
      const diff = row.get('[data-test="position-row-diff"]')
      expect(diff.classes()).not.toContain('diff-pos')
      expect(diff.classes()).not.toContain('diff-neg')
      expect(row.find('[data-test="position-row-diff-warning"]').exists()).toBe(false)
      expect(panel.text()).not.toContain('ag2601')
      const note = panel.get('[data-test="position-strategy-note"]')
      expect(note.text()).toBe('持仓评估数据未就绪')
      expect(note.attributes('data-position-eval-state')).toBe('not-ready')
      w.unmount()
    })

    it('status=unknown：实际行与合成行两列 —、无预警；合成行账户净仓 — 不伪造 0', async () => {
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
        position({ account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Long', volume: 2, seq: 10 }),
      ], { online_accounts: ['acc_a', 'acc_b'] }))
      setAlertsPayload({
        positions: [
          alertsEntry({ account_id: 'acc_a', instrument_id: 'rb2601', actual_net: null, strategy_net: 4, position_diff: null, status: 'unknown' }),
          alertsEntry({ account_id: 'acc_b', instrument_id: 'ag2601', actual_net: 0, strategy_net: 0, position_diff: null, status: 'unknown' }),
        ],
      })
      const w = await mountDashboard()

      const actual = rowOf(w, 'acc_a', 'rb2601')
      for (const testId of ['position-row-strategy-net', 'position-row-diff']) {
        const cell = actual.get(`[data-test="${testId}"]`)
        expect(cell.text()).toBe('—')
        expect(cell.classes()).toContain('cell-muted')
        expect(cell.attributes('title')).toBe('该合约尚未获得账户持仓快照，无法判定是否匹配')
      }
      expect(actual.find('[data-test="position-row-diff-warning"]').exists()).toBe(false)

      const synthetic = rowOf(w, 'acc_b', 'ag2601')
      expect(synthetic.attributes('data-position-kind')).toBe('synthetic')
      const net = synthetic.get('[data-test="position-row-net"]')
      expect(net.text()).toBe('—')
      expect(net.classes()).toContain('cell-muted')
      expect(net.attributes('title')).toBe('账户实际净仓不可判定，不以 0 冒充')
      expect(synthetic.get('[data-test="position-row-strategy-net"]').text()).toBe('—')
      expect(synthetic.get('[data-test="position-row-diff"]').text()).toBe('—')
      // 不可判定（actual_net=null）不计入净仓非零行
      expect(w.get('[data-test="position-aggregate"]').text()).toBe('1/2')
      w.unmount()
    })

    it('Unknown 方向：策略净仓保留数值、差值 — 按警示呈现（无涨跌色、不折算 0），实际行账户净仓仍「未知」', async () => {
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
        position({ account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Unknown', volume: 4, seq: 10 }),
      ], { online_accounts: ['acc_a', 'acc_b'] }))
      setAlertsPayload({
        positions: [
          alertsEntry({
            account_id: 'acc_a', instrument_id: 'rb2601', actual_net: null, strategy_net: 3,
            position_diff: null, status: 'mismatched', unknown_direction: true,
          }),
          alertsEntry({
            account_id: 'acc_b', instrument_id: 'ag2601', actual_net: null, strategy_net: -2,
            position_diff: null, status: 'mismatched', unknown_direction: true,
          }),
        ],
      })
      const w = await mountDashboard()

      for (const [account, instrument, strategyText] of [
        ['acc_a', 'rb2601', '+3'],
        ['acc_b', 'ag2601', '-2'],
      ] as const) {
        const row = rowOf(w, account, instrument)
        const strategy = row.get('[data-test="position-row-strategy-net"]')
        expect(strategy.text()).toBe(strategyText)
        expect(strategy.classes()).not.toContain('cell-muted')
        expect(strategy.attributes('title')).toBe('策略净仓（所有策略上报净手数之和，多正空负）')
        const diff = row.get('[data-test="position-row-diff"]')
        expect(diff.text()).toBe('—')
        expect(diff.text()).not.toBe('0')
        expect(diff.classes()).toContain('position-diff-warning')
        expect(diff.classes()).not.toContain('diff-pos')
        expect(diff.classes()).not.toContain('diff-neg')
        expect(diff.attributes('title'))
          .toBe('该合约存在未知方向（Unknown）的持仓，按不匹配警示；无法计算持仓差值')
        expect(diff.find('[data-test="position-row-diff-warning"]').exists()).toBe(true)
      }

      // 实际行账户净仓仍沿用既有「未知」口径（未知量不参与轧差）
      const actualNet = rowOf(w, 'acc_a', 'rb2601').get('[data-test="position-row-net"]')
      expect(actualNet.text()).toBe('未知')
      expect(actualNet.classes()).toContain('cell-muted')
      expect(actualNet.attributes('title'))
        .toBe('该合约存在网关没读懂方向的持仓行，净仓无法计入（已标记为「未知」，不是 0）')
      // 合成行账户净仓不可判定 → —
      const syntheticNet = rowOf(w, 'acc_b', 'ag2601').get('[data-test="position-row-net"]')
      expect(syntheticNet.text()).toBe('—')
      expect(syntheticNet.classes()).toContain('cell-muted')
      w.unmount()
    })

    it('ready 但评估结果缺失该合约：实际行两列 —、cell-muted、标题说明缺失、不宣称匹配', async () => {
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
        position({ instrument_id: 'rb2601', direction: 'Long', volume: 2, seq: 10 }),
      ]))
      setAlertsPayload({ positions: [] })
      const w = await mountDashboard()

      const row = rowOf(w, 'acc_a', 'rb2601')
      for (const testId of ['position-row-strategy-net', 'position-row-diff']) {
        const cell = row.get(`[data-test="${testId}"]`)
        expect(cell.text()).toBe('—')
        expect(cell.classes()).toContain('cell-muted')
        expect(cell.attributes('title')).toBe('评估结果中尚未包含该合约，无法判定是否匹配')
      }
      expect(row.find('[data-test="position-row-diff-warning"]').exists()).toBe(false)
      const note = w.get('.dashboard-panel--position [data-test="position-strategy-note"]')
      expect(note.text()).toBe('策略净仓来自后台评估')
      expect(note.attributes('data-position-eval-state')).toBe('ready')
      w.unmount()
    })

    it('未挂策略的持仓行纳入（策略净仓 0）并显示负差值 diff-neg（正=需买、负=需卖）', async () => {
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
        position({ instrument_id: 'rb2601', direction: 'Long', volume: 5, seq: 10 }),
      ]))
      setAlertsPayload({
        positions: [
          alertsEntry({ account_id: 'acc_a', instrument_id: 'rb2601', actual_net: 5, strategy_net: 0, position_diff: -5, status: 'mismatched' }),
        ],
      })
      const w = await mountDashboard()

      const row = rowOf(w, 'acc_a', 'rb2601')
      expect(row.get('[data-test="position-row-strategy-net"]').text()).toBe('0')
      const diff = row.get('[data-test="position-row-diff"]')
      expect(diff.text()).toBe('-5')
      expect(diff.classes()).toContain('diff-neg')
      expect(diff.classes()).not.toContain('diff-pos')
      expect(diff.attributes('title')).toBe('策略净仓 − 账户净仓 = -5（正=需买、负=需卖）')
      w.unmount()
    })

    it('锁仓净 0 且策略 0 的行默认显示且匹配：差值 0、无图标、无锁仓标记，title 宣称匹配', async () => {
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
        position({ instrument_id: 'ag2601', direction: 'Long', volume: 2, seq: 10 }),
        position({ instrument_id: 'ag2601', direction: 'Short', volume: 2, seq: 11 }),
      ]))
      setAlertsPayload({
        positions: [
          alertsEntry({ account_id: 'acc_a', instrument_id: 'ag2601', actual_net: 0, strategy_net: 0, position_diff: 0, status: 'matched' }),
        ],
      })
      const w = await mountDashboard()

      expect(rowKeys(w)).toEqual(['acc_a|ag2601'])
      const row = rowOf(w, 'acc_a', 'ag2601')
      expect(row.attributes('data-position-kind')).toBe('actual')
      const diff = row.get('[data-test="position-row-diff"]')
      expect(diff.text()).toBe('0')
      expect(diff.classes()).not.toContain('diff-pos')
      expect(diff.classes()).not.toContain('diff-neg')
      expect(diff.classes()).not.toContain('position-diff-warning')
      expect(diff.attributes('title')).toBe('策略净仓与账户净仓匹配（持仓差值 0）')
      expect(row.get('[data-test="position-row-strategy-net"]').text()).toBe('0')
      expect(row.get('[data-test="position-row-net"]').text()).toBe('0')
      // 不新增锁仓标记样式 / 元素
      expect(row.find('[data-test="position-row-diff-warning"]').exists()).toBe(false)
      expect(w.find('.dashboard-panel--position [class*="lock"]').exists()).toBe(false)

      // 「隐藏匹配行」对实际行的既有语义不变：净仓 0 且非未知方向 → 隐藏
      await w.get('[data-test="position-hide-matched"]').setValue(true)
      expect(positionRowEls(w)).toHaveLength(0)
      w.unmount()
    })

    it('隐藏匹配行：实际行按既有净仓/未知方向语义，合成行仅隐藏 matched；聚合数（隐藏前）不变', async () => {
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
        position({ account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Long', volume: 3, seq: 10 }),
        position({ account_id: 'acc_a', instrument_id: 'ag2601', direction: 'Long', volume: 2, seq: 11 }),
        position({ account_id: 'acc_a', instrument_id: 'ag2601', direction: 'Short', volume: 2, seq: 12 }),
        position({ account_id: 'acc_a', instrument_id: 'cu2601', direction: 'Unknown', volume: 1, seq: 13 }),
      ], { online_accounts: ['acc_a', 'acc_b'] }))
      setAlertsPayload({
        positions: [
          alertsEntry({ account_id: 'acc_a', instrument_id: 'rb2601', actual_net: 3, strategy_net: 3, position_diff: 0, status: 'matched' }),
          alertsEntry({ account_id: 'acc_a', instrument_id: 'ag2601', actual_net: 0, strategy_net: 0, position_diff: 0, status: 'matched' }),
          alertsEntry({
            account_id: 'acc_a', instrument_id: 'cu2601', actual_net: null, strategy_net: 1,
            position_diff: null, status: 'mismatched', unknown_direction: true,
          }),
          alertsEntry({ account_id: 'acc_b', instrument_id: 'ag2601', actual_net: 0, strategy_net: 0, position_diff: 0, status: 'matched' }),
          alertsEntry({ account_id: 'acc_b', instrument_id: 'zn2601', actual_net: 2, strategy_net: 4, position_diff: 2, status: 'mismatched' }),
        ],
      })
      const w = await mountDashboard()

      expect(rowKeys(w)).toEqual([
        'acc_a|ag2601', 'acc_a|cu2601', 'acc_a|rb2601', 'acc_b|ag2601', 'acc_b|zn2601',
      ])
      // 聚合：总数含 2 个合成行；净仓非零行 = 实际 acc_a|rb2601(3) + 合成 acc_b|zn2601(2)
      expect(w.get('[data-test="position-aggregate"]').text()).toBe('2/5')

      await w.get('[data-test="position-hide-matched"]').setValue(true)

      // 隐藏：实际 acc_a|ag2601（净 0 非未知方向）、合成 acc_b|ag2601（matched）；
      // 保留：未知方向实际行、非零实际行、非零合成行
      expect(rowKeys(w)).toEqual(['acc_a|cu2601', 'acc_a|rb2601', 'acc_b|zn2601'])
      expect(w.get('[data-test="position-aggregate"]').text()).toBe('2/5')
      w.unmount()
    })

    it('仅合成行（无实际持仓行、账户全集为空）时面板不落「持仓未知」，表内仍渲染合成行', async () => {
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([], { online_accounts: [] }))
      setAlertsPayload({
        positions: [
          alertsEntry({ account_id: 'acc_b', instrument_id: 'ag2601', actual_net: 0, strategy_net: 2, position_diff: 2, status: 'mismatched' }),
        ],
      })
      const w = await mountDashboard()

      expect(rowKeys(w)).toEqual(['acc_b|ag2601'])
      // positionHasAccounts 计入并集行：不再因为实际分组为空而弹「持仓未知」
      expect(w.find('[data-test="position-unknown-banner"]').exists()).toBe(false)
      expect(w.find('[data-test="position-empty"]').exists()).toBe(false)
      // 唯一合成行 actual_net=0 → 净仓非零行 0 / 全部行 1；有行时聚合数用成功色
      const aggregate = w.get('[data-test="position-aggregate"]')
      expect(aggregate.text()).toBe('0/1')
      expect(aggregate.classes()).toContain('dashboard-panel__aggregate--positive')
      w.unmount()
    })

    it('非 admin：合成行同样只渲染前 5 列、无操作列按钮、不可聚焦且双击不打开下单板', async () => {
      setRole('user')
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([
        position({ account_id: 'acc_a', instrument_id: 'rb2601', direction: 'Long', volume: 2, seq: 10 }),
      ], { online_accounts: ['acc_a', 'acc_b'] }))
      setAlertsPayload({
        positions: [
          alertsEntry({ account_id: 'acc_a', instrument_id: 'rb2601', actual_net: 2, strategy_net: 2, position_diff: 0, status: 'matched' }),
          alertsEntry({ account_id: 'acc_b', instrument_id: 'ag2601', actual_net: 0, strategy_net: 2, position_diff: 2, status: 'mismatched' }),
        ],
      })
      const w = await mountDashboard()

      const headers = w.get('.dashboard-panel--position thead tr').findAll('th').map(th => th.text())
      expect(headers).toEqual(['合约代码', '持仓差值', '账户净仓', '策略净仓', '账户'])
      expect(positionRowEls(w)).toHaveLength(2)
      expect(w.find('[data-test="position-order-entry"]').exists()).toBe(false)
      expect(w.findAll('.dashboard-panel--position td.dashboard-panel__op-col')).toHaveLength(0)

      const synthetic = rowOf(w, 'acc_b', 'ag2601')
      expect(synthetic.attributes('data-position-kind')).toBe('synthetic')
      expect(synthetic.attributes('tabindex')).toBeUndefined()
      expect(synthetic.attributes('title')).toBeUndefined()
      expect(synthetic.findAll('td')).toHaveLength(5)
      expect(synthetic.get('[data-test="position-row-strategy-net"]').text()).toBe('+2')
      const diff = synthetic.get('[data-test="position-row-diff"]')
      expect(diff.text()).toBe('+2')
      expect(diff.classes()).toContain('diff-pos')
      expect(diff.find('[data-test="position-row-diff-warning"]').exists()).toBe(true)
      await synthetic.trigger('dblclick')
      expect(useOrderTicket().isOpen.value).toBe(false)
      w.unmount()
    })
  })

  // ===== #1076：仪表盘禁选与行操作矩阵 =====
  //
  // 禁选作用域绑定 `.dashboard-panel:not(.dashboard-panel--messages)`：六个面板根都带
  // `.dashboard-panel` 与各自修饰类；消息面板是唯一例外。行操作矩阵的显隐由 CSS 媒体查询
  // 承担（dashboardScope.spec.ts 断言规则文本），这里断言模板侧的钩子与既有路径不被改动。
  describe('#1076 仪表盘禁选与行操作矩阵', () => {
    it('六个面板根都带 .dashboard-panel 与各自修饰类（绑定禁选作用域）', async () => {
      const w = await mountDashboard()
      expect(w.findAll('.dashboard-panel')).toHaveLength(6)
      for (const modifier of [
        'dashboard-panel--position',
        'dashboard-panel--fund',
        'dashboard-panel--orders',
        'dashboard-panel--market',
        'dashboard-panel--strategy',
        'dashboard-panel--messages',
      ]) {
        const panel = w.get(`.dashboard-panel.${modifier}`)
        expect(panel.classes()).toContain('dashboard-panel')
        expect(panel.classes()).toContain(modifier)
      }
      // 命中禁选作用域的恰是除消息面板外的五个面板；消息面板保持可选择 / 可复制
      expect(w.findAll('.dashboard-panel:not(.dashboard-panel--messages)')).toHaveLength(5)
      w.unmount()
    })

    it('admin：持仓 / 委托操作列表头与数据单元格同带 .dashboard-panel__op-col；资金表无操作列与行内刷新入口（#1121）', async () => {
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([position()]))
      vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([order({ order_id: 42 })]))
      vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([account()]))
      const w = await mountDashboard()

      const positionPanel = w.get('.dashboard-panel--position')
      const positionOpHeaders = positionPanel.findAll('thead th.dashboard-panel__op-col')
      expect(positionOpHeaders).toHaveLength(1)
      expect(positionOpHeaders[0].text()).toBe('操作')
      const positionOpCell = positionPanel.get('[data-test="position-row"] td.dashboard-panel__op-col')
      expect(positionOpCell.find('[data-test="position-order-entry"]').exists()).toBe(true)

      const ordersPanel = w.get('.dashboard-panel--orders')
      const ordersOpHeaders = ordersPanel.findAll('thead th.dashboard-panel__op-col')
      expect(ordersOpHeaders).toHaveLength(1)
      expect(ordersOpHeaders[0].text()).toBe('操作')
      const ordersOpCell = ordersPanel.get('[data-test="dashboard-order-row"] td.dashboard-panel__op-col')
      expect(ordersOpCell.find('[data-test="dashboard-order-cancel-entry"]').exists()).toBe(true)

      // 资金表已无操作列与行内刷新入口（#1076/#1121）：刷新入口在面板标题行
      const fundPanel = w.get('.dashboard-panel--fund')
      expect(fundPanel.findAll('.dashboard-panel__op-col')).toHaveLength(0)
      const fundOpHeaders = fundPanel.findAll('thead th').filter(th => th.text() === '操作')
      expect(fundOpHeaders).toHaveLength(0)
      expect(w.find('[data-test="fund-refresh"]').exists()).toBe(false)
      const refreshAll = fundPanel.get('[data-test="fund-refresh-all"]')
      expect(refreshAll.classes()).not.toContain('dashboard-panel__op-col')
      w.unmount()
    })

    it('非 admin：持仓 / 委托操作列不渲染（无钩子、无行内按钮），资金标题行批量刷新仍可用（#1121）', async () => {
      setRole('user')
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([position()]))
      vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([order({ order_id: 42 })]))
      vi.mocked(tdApi.getTradingAccounts).mockResolvedValue(fundListResponse([account()]))
      const w = await mountDashboard()

      expect(w.findAll('.dashboard-panel__op-col')).toHaveLength(0)
      expect(w.find('[data-test="position-order-entry"]').exists()).toBe(false)
      expect(w.find('[data-test="dashboard-order-cancel-entry"]').exists()).toBe(false)
      expect(w.find('[data-test="fund-refresh"]').exists()).toBe(false)
      expect(w.find('[data-test="fund-refresh-all"]').exists()).toBe(true)
      w.unmount()
    })

    it('既有行激活路径保持：持仓 / 委托行 title 提示与 tabindex 不变', async () => {
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([position()]))
      vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([order({ order_id: 42 })]))
      const w = await mountDashboard()

      const positionRow = w.get('[data-test="position-row"]')
      expect(positionRow.attributes('title')).toBe('双击或按 Enter 打开下单板（预填平仓单）')
      expect(positionRow.attributes('tabindex')).toBe('0')
      expect(positionRow.find('td.dashboard-panel__op-col').exists()).toBe(true)

      const orderRow = w.get('[data-test="dashboard-order-row"]')
      expect(orderRow.attributes('title')).toContain('双击或按 Enter 撤单')
      expect(orderRow.attributes('tabindex')).toBe('0')
      expect(orderRow.find('td.dashboard-panel__op-col').exists()).toBe(true)
      w.unmount()
    })

    it('既有可发现按钮属性保持；委托终态行操作单元格存在但无按钮（#788）', async () => {
      vi.mocked(tdApi.getPositions).mockResolvedValue(positionListResponse([position()]))
      vi.mocked(tdApi.getOrders).mockResolvedValue(orderListResponse([
        order({ order_id: 42, status: 'NotTraded' }),
        order({ order_id: 43, status: 'AllTraded', volume_traded: 10, sort_key: '002' }),
      ]))
      const w = await mountDashboard()

      const positionEntry = w.get('[data-test="position-order-entry"]')
      expect(positionEntry.element.tagName).toBe('BUTTON')
      expect(positionEntry.attributes('aria-label')).toContain('rb2601')
      expect(positionEntry.attributes('aria-label')).toContain('下单')
      expect(positionEntry.attributes('title')).toBe('打开下单板（预填平仓单）')

      const rows = w.findAll('[data-test="dashboard-order-row"]')
      expect(rows).toHaveLength(2)
      const openRow = rows.find(row => row.findAll('[data-test="dashboard-order-cancel-entry"]').length === 1)
      const terminalRow = rows.find(row => row.findAll('[data-test="dashboard-order-cancel-entry"]').length === 0)
      expect(openRow).toBeDefined()
      expect(terminalRow).toBeDefined()

      const cancelEntry = openRow!.get('[data-test="dashboard-order-cancel-entry"]')
      expect(cancelEntry.element.tagName).toBe('BUTTON')
      expect(cancelEntry.attributes('aria-label')).toContain('撤单')
      expect(cancelEntry.attributes('aria-label')).toContain('rb2601')
      expect(cancelEntry.attributes('title')).toBe('打开撤单对话框')

      // 终态行仍渲染操作单元格（admin 的 td.dashboard-panel__op-col），但格内无按钮
      expect(terminalRow!.find('td.dashboard-panel__op-col').exists()).toBe(true)
      expect(terminalRow!.find('td.dashboard-panel__op-col button').exists()).toBe(false)
      w.unmount()
    })
  })

  // ---- #845：消息面板元信息行补账户身份（父 spec #842「通知的账户身份」）----
  // 面板口径的相对时间文案依赖 `Date.now()`（如「3 分钟前」），断言只钉段落顺序与账户段取舍。
  describe('#845 消息面板元信息行', () => {
    it('按「相对时间 · 账户 · 来源」渲染，账户用展示名', async () => {
      vi.mocked(tdApi.listAccounts).mockResolvedValue({
        available: true,
        accounts: [
          { account_id: '00001', account_name: '我的主账户', gateway: 'dztd_ctp', enabled: true },
        ],
      })
      useNotifyStore().push(
        '账户 我的主账户 查询到 29121 个合约', 'dztd_ctp', 'error', false, 1000, 1, '00001',
      )
      const w = await mountDashboard()
      const meta = w.get('.dashboard-panel__msg-meta')
      // 三段固定顺序：相对时间在首、账户居中、来源在末（父 spec「通知的账户身份」第一条）
      expect(meta.text()).toMatch(/^\d+ (秒|分钟|小时|天)前 · 我的主账户 · dztd_ctp$/)
      // 有展示名时不再重复渲染账户 ID
      expect(meta.text()).not.toContain('00001')
      // 行被行末省略号截断时，完整内容靠悬停可读（父 spec 用户故事 4）
      expect(meta.attributes('title')).toBe(meta.text())
      w.unmount()
    })

    it('账户标识缺失（进程级通知）→ 账户段整段不渲染，也不回落成来源名', async () => {
      useNotifyStore().push('行情网关重连失败', 'dzmd_ctp', 'warning')
      const w = await mountDashboard()
      const text = w.get('.dashboard-panel__msg-meta').text()
      // 只剩两段：回落成来源名会渲染出 `dzmd_ctp · dzmd_ctp`
      expect(text).toMatch(/^\d+ (秒|分钟|小时|天)前 · dzmd_ctp$/)
      w.unmount()
    })

    it('注册表镜像未加载 → 账户段回落显示账户 ID', async () => {
      useNotifyStore().push('账户 00009 已登出', 'dztd_ctp', 'error', false, 1000, 1, '00009')
      const w = await mountDashboard()
      expect(w.get('.dashboard-panel__msg-meta').text()).toContain('· 00009 · dztd_ctp')
      w.unmount()
    })
  })

  // ---- #1312：消息面板折叠最近明细展示（契约 notify-ui / ADR 0098 决策 7）----
  describe('#1312 消息面板折叠最近明细展示', () => {
    it('折叠条目主展示最新 recent 文案 + ×count，不显示过期首条', async () => {
      useNotifyStore().push('平今仓位不足', 'dztd_ctp', 'warning', false, 100, 3, undefined, [
        { timestamp: 100, message: '第一次平今仓位不足' },
        { timestamp: 200, message: '第二次平今仓位不足' },
        { timestamp: 300, message: '最近一次平今仓位不足' },
      ])
      const w = await mountDashboard()
      const panel = w.get('.dashboard-panel--messages')
      const msgText = panel.get('.dashboard-panel__msg-text').text()
      expect(msgText).toContain('最近一次平今仓位不足')
      expect(msgText).toContain('×3')
      expect(panel.text()).not.toContain('第一次平今仓位不足')
      const btn = panel.get('[data-test="dashboard-notify-expand"]')
      expect(btn.attributes('type')).toBe('button')
      expect(btn.attributes('aria-expanded')).toBe('false')
      expect(btn.text()).toContain('展开最近 3 条')
      w.unmount()
    })

    it('展开显示最近 N 条（最新在前、带相对时间）并可收起', async () => {
      useNotifyStore().push('平今仓位不足', 'dztd_ctp', 'warning', false, 100, 3, undefined, [
        { timestamp: 100, message: '第一次平今仓位不足' },
        { timestamp: 200, message: '第二次平今仓位不足' },
        { timestamp: 300, message: '最近一次平今仓位不足' },
      ])
      const w = await mountDashboard()
      expect(w.find('[data-test="dashboard-notify-recent"]').exists()).toBe(false)

      await w.get('[data-test="dashboard-notify-expand"]').trigger('click')
      await nextTick()
      const btn = w.get('[data-test="dashboard-notify-expand"]')
      expect(btn.attributes('aria-expanded')).toBe('true')
      expect(btn.text()).toBe('收起')
      const items = w.findAll('[data-test="dashboard-notify-recent-item"]')
      expect(items).toHaveLength(3)
      expect(items.map(i => i.find('.dashboard-panel__msg-recent-msg').text()))
        .toEqual(['最近一次平今仓位不足', '第二次平今仓位不足', '第一次平今仓位不足'])
      for (const item of items) {
        expect(item.find('.dashboard-panel__msg-recent-time').text())
          .toMatch(/^\d+ (秒|分钟|小时|天)前$/)
      }

      await btn.trigger('click')
      await nextTick()
      expect(w.find('[data-test="dashboard-notify-recent"]').exists()).toBe(false)
      expect(w.get('[data-test="dashboard-notify-expand"]').attributes('aria-expanded')).toBe('false')
      expect(w.get('[data-test="dashboard-notify-expand"]').text()).toContain('展开最近 3 条')
      w.unmount()
    })

    it('count > recent.length 时显示「最近 20 条，共 25 次」摘要', async () => {
      const recent = Array.from({ length: 20 }, (_, i) => ({
        timestamp: 100 + i,
        message: `历史事件 ${i}`,
      }))
      useNotifyStore().push('折叠首条', 'dztd_ctp', 'error', false, 200, 25, undefined, recent)
      const w = await mountDashboard()
      const panel = w.get('.dashboard-panel--messages')
      expect(panel.get('[data-test="dashboard-notify-recent-summary"]').text())
        .toBe('最近 20 条，共 25 次')
      expect(panel.get('.dashboard-panel__msg-text').text()).toContain('历史事件 19')
      w.unmount()
    })

    it('无 recent 的旧条目回落顶层首条 + ×count，不渲染展开按钮与摘要', async () => {
      useNotifyStore().push('旧数据首条', 'dztd_ctp', 'warning', false, 100, 5)
      const w = await mountDashboard()
      const panel = w.get('.dashboard-panel--messages')
      expect(panel.text()).toContain('旧数据首条')
      expect(panel.text()).toContain('×5')
      expect(panel.find('[data-test="dashboard-notify-expand"]').exists()).toBe(false)
      expect(panel.find('[data-test="dashboard-notify-recent-summary"]').exists()).toBe(false)
      w.unmount()
    })
  })
})
