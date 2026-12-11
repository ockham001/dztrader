<script setup lang="ts">
import { ref, computed, onMounted, onUnmounted, type Ref } from 'vue'
import StatusIndicator from '@/components/shared/StatusIndicator.vue'
import Icon from '@/components/shared/Icon.vue'
import { processStateText, processStateColor } from '@/composables/useProcessState'
import { formatSignedVolume, formatTdDate, positionDetailTexts } from '@/composables/tdPositionView'
import { TD_POSITION_DETAIL_COLUMNS, type TdPositionGroup } from '@/composables/tdPositionView'
import {
  tdPanelEmptyText,
  tdPanelNoOnlineBannerText,
  tdPanelState,
  tdPanelUnknownBannerText,
  type TdPanelState,
} from '@/composables/tdPanelState'
import {
  formatDepositWithdraw,
  formatFundDateLabel,
  formatTdMoney,
  isTdAccountOnline,
} from '@/composables/tdFundView'
import {
  TD_ACCOUNT_STATUS_NO_DATA,
  tdAccountStatusView,
  type TdAccountStatusView,
} from '@/composables/tdAccountSession'
import { formatAgeAgo } from '@/composables/format'
import { formatTdAvgPrice, formatTdPrice, formatTdTime, tdOrderStatusText } from '@/composables/tdOrderView'
import { closePrefillFromPosition } from '@/composables/orderTicket'
import { isCancelDialogOpenable } from '@/composables/orderCancel'
import { useOrderCancelDialog } from '@/composables/useOrderCancelDialog'
import { useOrderTicket } from '@/composables/useOrderTicket'
import { useMarketSourcesStore } from '@/stores/marketSources'
import { useTdPositionsStore } from '@/stores/tdPositions'
import { useTdTradingAccountsStore } from '@/stores/tdTradingAccounts'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { useTdOrdersStore } from '@/stores/tdOrders'
import { useAuthStore } from '@/stores/auth'
import { useNotifyStore } from '@/stores/notify'
import CancelOrderDialog from '@/components/trading/CancelOrderDialog.vue'
import type { TdOrderRow } from '@/types/generated'

const marketSourcesStore = useMarketSourcesStore()
const positionsStore = useTdPositionsStore()
const fundsStore = useTdTradingAccountsStore()
const tdAccountsStore = useTdAccountsStore()
const authStore = useAuthStore()
/** 下单板控制器：打开状态与预填走模块单例（浮窗本体挂在 App.vue 顶层、壳层之外，#552/#554） */
const ticket = useOrderTicket()
/**
 * 仅管理员可下单（#549 user story 40/41：普通用户能看交易数据但看不到下单入口）。
 * 这是**界面层**边界；权威边界在服务端（契约 rest §2.9.12 预检 1 回 403 admin_required）。
 * 判定复用 store 的 `isAdmin`（唯一判定源），不在这里重写 `role === 'admin'`。
 */
const isAdmin = computed(() => authStore.isAdmin)

// 账户展示名解析（ADR 0056 决策 9 / 契约 td-config §8）：持仓分组与资金行的账户列在模板里
// 按 `account_id` 现查 `tdAccountsStore.displayName`（空则回落 id）。持仓/资金行来自 REST
// 基线与 WS 增量，改名后不会重推，只有渲染时现查才能让历史行立刻显示新名字——不得缓存名字
// 副本；过滤与业务键始终是 `account_id`（名字只用于展示）。

// 行情面板：复用 store 的 sources，与行情源页面同步
const marketOnlineCount = computed(
  () => marketSourcesStore.sources.filter(s => s.loginState === 'online').length,
)
const marketTotalCount = computed(() => marketSourcesStore.sources.length)

// 行情进程状态标签：仅在非 running 状态显示（running 时由 StatusIndicator 表达）
// running 时不显示标签，避免与 StatusIndicator 的"已登录"冗余；文案复用共享 processStateText
function marketProcessStateText(state: string | null): string {
  if (!state || state === 'running') return ''
  return processStateText(state)
}

// === Types ===
interface StrategyRow {
  name: string
  id: string
  lang: string
  running: boolean
}

// === 持仓面板：真实数据（#249，契约 rest §2.9.4 / 契约 webui-ws §2.5/§5）===
// 面板接的是 `stores/tdPositions`（REST 基线 + WS 绝对态增量 + 降级退避）。
// 一行 = (account_id, instrument_id)（用户确认口径）：契约行是 (account, instrument,
// direction) 三元组，面板按合约分组，默认显示轧差后的账户净仓，多/空明细进可展开详情列。
//
// 策略列（策略净仓 / 逐策略净仓 / 持仓差值）**保留列位置显示「—」**：策略维度的持仓归属
// 尚未建立（策略侧记账只在策略进程内，契约 strategy §「策略逻辑持仓」），不能拿账户净仓
// 冒充策略净仓。列位置保留是为了布局稳定 + 让读者看到「这里将来会有数据」。

/**
 * 策略名列表（**演示数据**的一部分）：策略维度持仓归属尚未建立，这些列只保留位置显示「—」。
 * 与账户/委托/策略/消息面板同属 issue #200 的演示数据块。
 */
const strategyNames = ['长线', '中线', '短线1号', '短线2号', '多因子一号']

/** 详情列（多总/多今/多昨/多冻结/多均价 × 空方）默认隐藏，勾选后展开 */
const showPositionDetail = ref(false)

/** 详情列表头（顺序与 `positionDetailTexts` 的返回值一一对应） */
const positionDetailColumns = TD_POSITION_DETAIL_COLUMNS

/** 面板行数（聚合数用）：一行 = 一个 (账户, 合约) */
const positionAggregate = computed(() => {
  const total = positionsStore.groups.length
  if (total === 0) return '0/0'
  const netted = positionsStore.groups.filter(group => group.netVolume !== 0).length
  // 匹配数 = 净仓非零的行（与「隐藏匹配行」勾选框的口径一致：勾上后隐藏净仓为零的行）
  return `${netted}/${total}`
})

/**
 * 「隐藏匹配行」勾选框：原先是无逻辑的假交互（issue #200 遗留）。
 * 现在接真实语义：勾上后隐藏**账户净仓为零**的行（多空锁仓 / 已全平但仍残留今昨明细的行）——
 * 这类行对"当前风险敞口"没有贡献，但仍在列表里占位。聚合数始终按全部行计算（匹配数/总数），
 * 因此勾选不会让分母跳动。
 */
const hideMatchedPositions = ref(false)

const visiblePositionGroups = computed(() => {
  if (!hideMatchedPositions.value) return positionsStore.groups
  // 未知方向行的净仓恒为 0（未知量不参与轧差），但它**不是**「净仓为零可隐藏」的行：
  // 隐藏它等于把一个真实存在、而网关又读不懂的持仓从列表里抹掉（#367 用户故事 9）。
  return positionsStore.groups.filter(
    group => group.netVolume !== 0 || group.hasUnknownDirection,
  )
})

/**
 * 双击持仓行 → 下单板（#554）：**只预填、不自动提交**（票面明确）。
 *
 * 预填规则在纯函数 `closePrefillFromPosition`（方向取净仓反向、手数取绝对值、开平为平仓、
 * 价格留空；净仓为 0/锁仓退化为新建单）。这里传的是面板口径的净仓 `group.netVolume`——
 * 与用户在这一行看到的「账户净仓」是同一个数，避免「双击后的手数」与「屏幕上的净仓」对不上。
 *
 * 仅 admin：普通用户看不到下单入口（#549 user story 41）；服务端仍是权威边界（403）。
 */
function openPositionOrderTicket(group: TdPositionGroup): void {
  if (!isAdmin.value) return
  ticket.openWith(closePrefillFromPosition({
    account_id: group.account_id,
    instrument_id: group.instrument_id,
    net_volume: group.netVolume,
  }))
}

/** 面板级数据日期标签：各行锚点日可能不同（多账户），只标一个日期会说谎 */
const positionDateLabel = computed<string>(() => {
  const dates = positionsStore.anchorDates
  if (dates.length === 0) return ''
  const shown = dates.map(formatTdDate).join(' / ')
  return `数据日期 ${shown}`
})

/** 净仓文案：正数带 +、负数原样、零显示 0（零是合法真实值，不是不可用） */
function netVolumeText(volume: number): string {
  return formatSignedVolume(volume)
}

/**
 * 存在未知方向行的分组：净仓口径不包含这些行（契约 rest §2.9.3「未知值不得映射到其他
 * 取值」），所以单元格里的数字**不是**该合约的真实敞口。此类行显示「未知」而不是 0——
 * 0 会被读成「已平仓」，正是 issue #367 用户故事 9 要消灭的「看起来正常的错误值」。
 */
function netVolumeDisplay(group: TdPositionGroup): string {
  return group.hasUnknownDirection ? '未知' : netVolumeText(group.netVolume)
}

/** 净仓单元格类名（红涨绿跌，复用 dashboard.css 既有口径） */
function netVolumeClass(volume: number): string {
  return volume > 0 ? 'diff-pos' : volume < 0 ? 'diff-neg' : ''
}

/** 净仓单元格类名：未知方向不染涨跌色（它不是敞口，中性色 + tooltip 说明） */
function netVolumeCellClass(group: TdPositionGroup): string {
  return group.hasUnknownDirection ? 'cell-muted' : netVolumeClass(group.netVolume)
}

/** 净仓单元格 tooltip：未知方向行必须说明「为什么不显示数字」 */
function netVolumeTitle(group: TdPositionGroup): string {
  return group.hasUnknownDirection
    ? '该合约存在网关没读懂方向的持仓行，净仓无法计入（已标记为「未知」，不是 0）'
    : ''
}

// === 持仓账户筛选（契约 webui-ws §5 第 11 条）===
// 选项来源 = 账户全集（在线集合 ∪ 行内账户），不是仅 online_accounts；筛选变化丢弃游标从首页重拉
// （由 store 的 setAccountFilter 负责）。
const positionFilterOpen = ref(false)

/** 筛选按钮文案：空筛选 / 全选 = 「全部账户（N）」 */
const positionFilterLabel = computed<string>(() => {
  const total = positionsStore.accounts.length
  if (total === 0) return '账户 0'
  if (positionsStore.allAccountsSelected || positionsStore.effectiveAccounts.length === 0) {
    return `全部账户（${total}）`
  }
  return `账户 ${positionsStore.effectiveAccounts.length}/${total}`
})

function isPositionAccountSelected(account: string): boolean {
  if (positionsStore.allAccountsSelected) return true
  return positionsStore.accountFilter.has(account)
}

/** 唯一生效账户时禁用取消：空筛选在契约里 = 全部在线账户（rest §2.9.2），会显示更多数据 */
function isLastPositionAccount(account: string): boolean {
  const effective = positionsStore.effectiveAccounts
  return effective.length === 1 && effective[0] === account
}

/** 切换单个账户（不允许取消最后一个；重置重拉由 store 负责） */
function togglePositionAccount(account: string): void {
  const all = positionsStore.accounts
  const next = positionsStore.allAccountsSelected
    ? all.filter(item => item !== account)
    : all.filter(item => (
        item === account ? !positionsStore.accountFilter.has(item) : positionsStore.accountFilter.has(item)
      ))
  if (next.length === 0) return
  void positionsStore.setAccountFilter(next)
}

function selectAllPositionAccounts(): void {
  void positionsStore.selectAllAccounts()
}

/**
 * 空态行的 colspan：固定列（合约/差值/净仓/策略净仓/账户/日期）+ 操作列（仅 admin）+
 * 策略列 + 详情列。「操作」列是 #554 加的（持仓行内「下单」入口）。
 */
const positionColumnCount = computed(
  () => 6 + (isAdmin.value ? 1 : 0) + strategyNames.length
    + (showPositionDetail.value ? positionDetailColumns.length : 0),
)

// === 资金面板：真实数据（#250，契约 rest §2.9.1/§2.9.4 / 契约 webui-ws §2.5/§5）===
// 面板接的是 `stores/tdTradingAccounts`（REST 基线 + WS 绝对态增量 + 降级退避）。
// 一行 = 一个在线账户（含 `has_data:false` 的无记录账户；#736 / ADR 0079 决策 2）；契约资金行的 date 是
// 各账户锚点日，可能早于当前交易日，读者必须从「数据日期」列/标签看得出这是旧快照。
//
// 金额一律用 `formatTdMoney`：null（无记录/不可用）显示占位「—」，绝不用 0 冒充。

/** 面板级数据日期标签：各账户锚点日可能不同，只标一个日期会说谎 */
const fundDateLabel = computed<string>(() => formatFundDateLabel(fundsStore.dataDates))

/** 标题栏聚合数：在线账户 / 资金行数（无行时 0/0，不拿在线集合冒充分母） */
const fundAggregate = computed<string>(() => (
  fundsStore.totalAccounts === 0
    ? '0/0'
    : `${fundsStore.onlineCount}/${fundsStore.totalAccounts}`
))

/**
 * 资金面板「状态」列 = 登录态（#509）：与交易账户页同一个 StatusIndicator、同一份
 * `tdAccounts` 行镜像与同一套推导（`tdAccountStatusView`：网关未跑/无进度都「未启动」，
 * 失败结论取行上的 `isFailed`），不再拿 `online_accounts` 投影成「在线/离线」——
 * 那是同一件事的另一种说法，正是用户「md 和 td 能否统一」反馈的落点。
 *
 * 缺行（资金行来自 REST 信封，`tdAccounts` 行镜像要等注册表重拉/首拉返回）回落
 * {@link TD_ACCOUNT_STATUS_NO_DATA}「未启动」：没有数据不等于未登录，更不等于失败。
 */
const fundStatusById = computed<Map<string, TdAccountStatusView>>(() => {
  const byId = new Map<string, TdAccountStatusView>()
  for (const row of tdAccountsStore.rows) {
    byId.set(row.account_id, tdAccountStatusView(row))
  }
  return byId
})

/**
 * 「结算单未确认」降级标记按账户（#790，契约 td-status §2.1/§2.4）：取 `tdAccounts` 行镜像的
 * 派生字段 `settlementUnconfirmed`（会话级降级，不是失败态）。资金行只按 id 取布尔，
 * 不深挖状态帧形状。
 */
const fundSettlementUnconfirmedById = computed<Set<string>>(() => {
  const ids = new Set<string>()
  for (const row of tdAccountsStore.rows) {
    if (row.settlementUnconfirmed) ids.add(row.account_id)
  }
  return ids
})

/**
 * 资金行 + 登录态：模板一处取全（`cells[1]` = StatusIndicator，刷新按钮仍走 online_accounts）。
 * `settlementUnconfirmed` 是本会话「结算单未确认」降级标记（#790，契约 td-status §2.1/§2.4），
 * 与失败徽章独立——别把两者混成同一格结论。
 */
const fundRowsView = computed(() => fundsStore.rows.map(row => ({
  ...row,
  login: fundStatusById.value.get(row.account_id) ?? TD_ACCOUNT_STATUS_NO_DATA,
  settlementUnconfirmed: fundSettlementUnconfirmedById.value.has(row.account_id),
})))

// === 交易面板空态状态机（#358，契约 webui-ws §5 第 13 条；#736 增「无在线账户」态）===
// 评审实测（2026-11-18 仪表盘评审 P0-1）：`/api/td/accounts` 回 available:false 而
// `/api/td/positions` 回 available:true + items:[] 时，屏幕渲染成「暂无持仓 + 绿 0/0」——
// 「无法确认数据」被说成「空仓正常」。判定抽到 `composables/tdPanelState` 纯函数里，
// 持仓/资金/委托三个面板消费同一个状态机（六态互斥，优先级 degraded → loading → error →
// no-online-accounts → no-accounts → empty）；三个 store 的公共字段映射收敛在 panelStateOf
// （同一事实只有一处）。
//
// 「账户全集」的取法（各面板按其 store 的账户真相源）：
// - 持仓：`accounts`（在线集合 ∪ 行内 account_id，服务端只返回在线账户）；
// - 资金：`rows`（一行 = 一个在线账户，含 has_data:false，契约 rest §2.9.4）；
// - 委托：`rows`（有委托行即已知账户）/ `onlineAccounts`（无行但有在线账户 = 已知空数据）。
// 三者都并入 `onlineAccounts`：信封声明有在线账户时，即使行集为空也是「已知账户，无数据」。
// 这个兜底在稳态下是冗余的（store 保证账户全集 ⊇ 在线集合），保留是为了覆盖基线翻页的
// 中间窗口——`loadBaseline` 逐页 await 期间先写 `onlineAccounts`、翻完才重建账户全集，
// 那一瞬「在线集合非空而账户全集还是空的」确实成立。
//
// #736 / ADR 0079 决策 1：仪表盘是**实时视图**，只展示在线（Ready）账户。因此「有已登记
// 账户但都不在线」是确定事实（`no-online-accounts`），不能落进「账户未知」或「暂无」。

/** 账户注册表是否已知且非空（`no-online-accounts` 判定的必要前提，ADR 0079 决策 1） */
const hasRegisteredAccounts = computed<boolean>(
  () => tdAccountsStore.available && tdAccountsStore.registry.length > 0,
)

/** 持仓面板是否已知账户（账户全集或在线集合非空） */
const positionHasAccounts = computed<boolean>(
  () => positionsStore.accounts.length > 0 || positionsStore.onlineAccounts.length > 0,
)

/** 资金面板是否已知账户（资金行集合即在线账户集合；信封在线集合兜底，理由同上） */
const fundHasAccounts = computed<boolean>(
  () => fundsStore.rows.length > 0 || fundsStore.onlineAccounts.length > 0,
)

/** 三个列表 store 在「空态判定」上的公共字段（持仓/资金/委托同形） */
interface TdPanelStateSource {
  available: boolean
  loading: boolean
  initialized: boolean
  error: string | null
}

/** store 字段 → 六态状态机的唯一映射（避免三份逐字同构的 computed） */
function panelStateOf(
  source: TdPanelStateSource,
  hasAccounts: boolean,
  hasOnlineAccounts: boolean,
): TdPanelState {
  return tdPanelState({
    available: source.available,
    loading: source.loading,
    initialized: source.initialized,
    error: source.error,
    hasAccounts,
    hasOnlineAccounts,
    hasRegisteredAccounts: hasRegisteredAccounts.value,
  })
}

/** 持仓面板空态状态（仅在无行可渲染时消费；有行时空态槽位不渲染） */
const positionPanelState = computed<TdPanelState>(
  () => panelStateOf(positionsStore, positionHasAccounts.value, positionsStore.onlineAccounts.length > 0),
)

/** 资金面板空态状态（同上） */
const fundPanelState = computed<TdPanelState>(
  () => panelStateOf(fundsStore, fundHasAccounts.value, fundsStore.onlineAccounts.length > 0),
)

/** 持仓空态槽位文案（降级 / 加载中 / 加载失败 / 无在线账户 / 持仓未知 / 暂无持仓 六选一） */
const positionEmptyText = computed<string>(() => tdPanelEmptyText(positionPanelState.value, 'position'))

/** 资金空态槽位文案（同上，资金口径） */
const fundEmptyText = computed<string>(() => tdPanelEmptyText(fundPanelState.value, 'fund'))

/** 持仓未知态提示条文案（no-accounts 时渲染，中性色） */
const positionUnknownBanner = computed<string>(() => tdPanelUnknownBannerText('position'))

/** 资金未知态提示条文案（同上） */
const fundUnknownBanner = computed<string>(() => tdPanelUnknownBannerText('fund'))

/** 持仓「无在线账户」提示条文案（no-online-accounts 时渲染，与未知条同位置/同中性色，#736） */
const positionNoOnlineBanner = computed<string>(() => tdPanelNoOnlineBannerText('position'))

/** 资金「无在线账户」提示条文案（同上） */
const fundNoOnlineBanner = computed<string>(() => tdPanelNoOnlineBannerText('fund'))

/** 该账户资金行是否可手动刷新（契约 webui-ws §5 第 15 条：离线行不得发起） */
function canRefreshFunds(accountId: string): boolean {
  return isTdAccountOnline(accountId, fundsStore.onlineAccounts)
}

/** 点击行内刷新：fire-and-forget；pending 由 store 管理（同账户新 seq / 3s 超时清除） */
async function onRefreshFunds(accountId: string): Promise<void> {
  await fundsStore.refreshAccount(accountId)
}

// === 委托面板：真实数据（#523；契约 rest §2.9.3 / webui-ws §2.5）===
// 数据源 = `stores/tdOrders`（REST 基线 + WS `td_order_report` 增量 + 约 10Hz 批量合并），
// 与「交易数据」页的委托列表是**同一个 store**，不另建链路。
// 展示仍是只读；唯一的写动作是**撤单**（#556：双击/Enter/行内按钮 → 撤单对话框）。
// 下单与改价不在这里：下单是独立的非模态浮窗（#554），改价是撤单对话框上的后续增强（#557）。
// 报表字段按契约 §2.9.3：价格用行内 `price_decimals`、时间用距午夜秒数（不做时区转换）。
const ordersStore = useTdOrdersStore()

/**
 * 状态 → **视觉**映射（icon / tag 类 / 行类）。
 *
 * 文案**不在这里**：契约枚举 → 文案的唯一实现是 `tdOrderStatusText`（composables/tdOrderView，
 * 与「交易数据」页共用）。本视图只补面板自己的视觉词汇，否则同一枚举会出现两套词
 * （旧实现把 Submitting 叫「未成交」、Rejected 叫「废单」，与单源「提交中」/「已拒绝」冲突）。
 */
interface OrderStatusVisual {
  icon: 'pending' | 'filled' | 'cancelled' | 'rejected'
  tagClass: string
  rowClass: string
}

function orderStatusVisual(status: TdOrderRow['status']): OrderStatusVisual {
  switch (status) {
    case 'AllTraded':
      return { icon: 'filled', tagClass: 'ds-tag--success', rowClass: '' }
    case 'PartTraded':
      return { icon: 'pending', tagClass: 'ds-tag--alert', rowClass: '' }
    case 'NotTraded':
    case 'Submitting':
      return { icon: 'pending', tagClass: '', rowClass: '' }
    case 'Cancelled':
      return { icon: 'cancelled', tagClass: '', rowClass: 'order-row--cancelled' }
    case 'PartTradedCancelled':
      // 终态：部分成交后全部撤销。视觉与 `Cancelled` 同族（灰图标 + 整行文字色下沉），
      // **不能落进 default**——default 的 `pending` 图标会让它被「仅挂单」过滤当成挂单。
      return { icon: 'cancelled', tagClass: '', rowClass: 'order-row--cancelled' }
    case 'Rejected':
      return { icon: 'rejected', tagClass: 'ds-tag--danger', rowClass: 'order-row--rejected' }
    default:
      return { icon: 'pending', tagClass: '', rowClass: '' }
  }
}

/**
 * 面板行视图模型（把契约行转成表格需要的展示串）。
 * 空字段一律显示占位 `—`，**不渲染假数据**。
 */
interface OrderPanelRow {
  orderId: number
  contract: string
  icon: OrderStatusVisual['icon']
  source: string
  account: string
  direction: 'buy' | 'sell' | 'none'
  filled: string
  price: string
  avgPrice: string
  time: string
  tagText: string
  tagClass: string
  rowClass: string
  /** 是否给撤单入口（终态行不给，见 `isCancelDialogOpenable`；#788） */
  openable: boolean
}

const PLACEHOLDER = '—'

/**
 * 撤单对话框（#556）：对话框语义收在 composable 里，「哪一行能双击 / 打开哪一笔 / 关掉什么」
 * 只有一份（交易数据页委托 tab 自 #737 / ADR 0079 决策 4 起只读，当前入口只在仪表盘）。
 *
 * **仅 admin**（契约 rest §2.9.13 预检 1 回 403 是权威边界，这里只是界面层收敛）：
 * `canCancel` 也由该 composable 提供，**不在这里另写一份 `authStore.isAdmin`**——两份判定
 * 迟早只改一处，就会出现「这个入口能撤、那个入口不能」的错位。
 */
const cancelDialog = useOrderCancelDialog()
const canCancel = cancelDialog.canCancel

/**
 * 双击 / Enter / 行内按钮的**唯一入口**。
 *
 * 两道守卫：**终态行不打开**（#788：入口本身就不渲染，这里再按现查的活行判一次——投影行与
 * store 之间可能隔着一次推送，点击落到的是 store 的当前状态）；其余不可撤状态照常打开，由
 * 对话框说明原因（票面：不给灰按钮让人猜）。参数是 `order_id`，由 composable 从 store 现查
 * 活行，因此撤单结果经 WS 推送到达时对话框里的状态会自动更新。
 */
function openCancelDialog(orderId: number): void {
  if (!canCancel.value) return
  const row = ordersStore.rows.find(item => item.order_id === orderId)
  if (!row) return
  if (!isCancelDialogOpenable(row)) return
  cancelDialog.open(row)
}

const orderRows = computed<OrderPanelRow[]>(() =>
  ordersStore.rows.slice(0, 200).map((row) => {
    const visual = orderStatusVisual(row.status)
    const direction: OrderPanelRow['direction'] =
      row.direction === 'Long' ? 'buy' : row.direction === 'Short' ? 'sell' : 'none'
    return {
      orderId: row.order_id,
      contract: row.instrument_id || PLACEHOLDER,
      icon: visual.icon,
      source: row.strategy_id || PLACEHOLDER,
      account: row.account_id || PLACEHOLDER,
      direction,
      filled: `${row.volume_traded}/${row.volume}`,
      price: formatTdPrice(row.price, row.price_decimals),
      avgPrice: formatTdAvgPrice(row.avg_price, row.avg_price_decimals),
      time: formatTdTime(row.time),
      tagText: tdOrderStatusText(row.status),
      tagClass: visual.tagClass,
      rowClass: visual.rowClass,
      // 入口判据与「窗口是否打开」共用同一个纯函数（#788），模板里不再各写一份状态比较
      openable: isCancelDialogOpenable(row),
    }
  }),
)

/** 仅挂单过滤（复选框接线）：未成交 / 部分成交视为挂单 */
const onlyPending = ref(false)
const visibleOrderRows = computed(() =>
  onlyPending.value
    ? orderRows.value.filter(r => r.icon === 'pending')
    : orderRows.value,
)

/** 委托面板是否已知账户（在线账户或已有委托行）——决定「委托未知」还是「暂无委托」 */
const orderHasAccounts = computed<boolean>(
  () => ordersStore.rows.length > 0 || ordersStore.onlineAccounts.length > 0,
)

/** 委托面板空态状态（与持仓/资金同一状态机：degraded → loading → error → no-online-accounts → no-accounts → empty） */
const orderPanelState = computed<TdPanelState>(
  () => panelStateOf(ordersStore, orderHasAccounts.value, ordersStore.onlineAccounts.length > 0),
)

/** 委托空态槽位文案（降级 / 加载中 / 加载失败 / 无在线账户 / 委托未知 / 暂无委托 六选一） */
const orderEmptyText = computed<string>(() => tdPanelEmptyText(orderPanelState.value, 'order'))

/** 委托未知态提示条文案（no-accounts 时渲染，中性色，与持仓/资金同口径） */
const orderUnknownBanner = computed<string>(() => tdPanelUnknownBannerText('order'))

/** 委托「无在线账户」提示条文案（no-online-accounts 时渲染，与未知条同位置/同中性色，#736） */
const orderNoOnlineBanner = computed<string>(() => tdPanelNoOnlineBannerText('order'))

/** 空表槽位文案：只有「状态机确认 empty + 仅挂单过滤」时「无挂单」才是已知事实；
 *  降级/加载/失败/未知时必须先说状态（不得把「无法确认」说成「无挂单」）。 */
const orderEmptySlotText = computed<string>(() =>
  onlyPending.value && orderRows.value.length > 0 && orderPanelState.value === 'empty'
    ? '无挂单'
    : orderEmptyText.value,
)

const strategyList: StrategyRow[] = [
  { name: '长线', id: 'ocm_001', lang: 'C/C++', running: true },
  { name: '中线', id: 'ocm_015', lang: 'Python', running: true },
  { name: '短线1号', id: 'ddb_nb', lang: 'C/C++', running: true },
  { name: '短线2号', id: 'ocm_013', lang: 'Python', running: false },
  { name: '多因子一号', id: 'ocm_101', lang: 'Python', running: true },
]

// === 消息面板：真实通知（契约 notify-ui / rest §2.6，ADR 0060）===
// 数据源 = useNotifyStore()：REST 历史基线（App.vue 登录后拉一次）+ WS `notify_ui` 增量。
// 已是 dzweb 折叠后的结果（ADR 0060 决策 4），`count > 1` 时行尾显示 ×N。
const notifyStore = useNotifyStore()
const notifyRows = computed(() => notifyStore.recent)

/**
 * 相对时间（「3 分钟前」）——面板空间有限，绝对时间留给「查看全部」抽屉。
 * 取整与单位档只有 `formatAgeAgo` 一份（composables/format）；本视图只把毫秒时间戳
 * 换算成秒，不复制第二套「多久以前」口径（#539 M6）。
 */
function relativeTime(ts: number): string {
  return formatAgeAgo(Math.max(0, Math.floor((Date.now() - ts) / 1000)))
}

// === 面板聚合数：一律由行数据计算（issue #200）===
// 历史版本硬编码 2/3、7/8、2/12、5/5 与展示行互相矛盾；此处改为派生，
// 行数据变化时聚合数自动跟随，不可能再漂移。
const ordersAggregate = computed(
  () => `${orderRows.value.filter(o => o.icon === 'pending').length}/${orderRows.value.length} 笔`,
)
const strategyAggregate = computed(
  () => `${strategyList.filter(s => s.running).length}/${strategyList.length}`,
)
const strategyFooter = computed(
  () => `总计: ${strategyList.length} 已加载, ${strategyList.filter(s => !s.running).length} 已停止`,
)

// === Splitter state (flex-grow values) ===
const leftFlex = ref(1)
const rightFlex = ref(0.382)
const positionFlex = ref(1.618)
const bottomFlex = ref(1)
const fundFlex = ref(1)
const orderFlex = ref(1.618)
const marketFlex = ref(1)
const strategyFlex = ref(1.618)
const msgFlex = ref(1.618)

// === Template refs for container measurement ===
const dashboardContent = ref<HTMLElement | null>(null)
const leftPanelEl = ref<HTMLElement | null>(null)
const bottomPanelEl = ref<HTMLElement | null>(null)
const rightPanelEl = ref<HTMLElement | null>(null)

// === Splitter drag logic ===
interface DragInfo {
  axis: 'x' | 'y'
  startPos: number
  containerSize: number
  total: number
  apply: (deltaRatio: number) => void
}

const dragInfo = ref<DragInfo | null>(null)

function startTwoPanelDrag(
  e: MouseEvent,
  axis: 'x' | 'y',
  container: HTMLElement,
  flexA: Ref<number>,
  flexB: Ref<number>,
): void {
  e.preventDefault()
  const containerSize = axis === 'x' ? container.clientWidth : container.clientHeight
  const total = flexA.value + flexB.value
  const startA = flexA.value
  dragInfo.value = {
    axis,
    startPos: axis === 'x' ? e.clientX : e.clientY,
    containerSize,
    total,
    apply: (deltaRatio: number) => {
      const newA = Math.max(0.1, Math.min(total - 0.1, startA + deltaRatio))
      flexA.value = newA
      flexB.value = total - newA
    },
  }
  window.addEventListener('mousemove', onSplitterMouseMove)
  window.addEventListener('mouseup', onSplitterMouseUp)
}

function startMarketDrag(e: MouseEvent): void {
  if (!rightPanelEl.value) return
  e.preventDefault()
  const containerSize = rightPanelEl.value.clientHeight
  const total = marketFlex.value + strategyFlex.value + msgFlex.value
  const startMarket = marketFlex.value
  const startStrategy = strategyFlex.value
  const startMsg = msgFlex.value
  dragInfo.value = {
    axis: 'y',
    startPos: e.clientY,
    containerSize,
    total,
    apply: (deltaRatio: number) => {
      const newMarket = Math.max(0.1, Math.min(total - 0.2, startMarket + deltaRatio))
      const actualDelta = newMarket - startMarket
      const restTotal = startStrategy + startMsg
      if (restTotal > 0.001) {
        strategyFlex.value = startStrategy - actualDelta * (startStrategy / restTotal)
        msgFlex.value = startMsg - actualDelta * (startMsg / restTotal)
      }
      marketFlex.value = newMarket
    },
  }
  window.addEventListener('mousemove', onSplitterMouseMove)
  window.addEventListener('mouseup', onSplitterMouseUp)
}

function startStrategyMsgDrag(e: MouseEvent): void {
  if (!rightPanelEl.value) return
  e.preventDefault()
  const containerSize = rightPanelEl.value.clientHeight
  const total = strategyFlex.value + msgFlex.value
  const startStrategy = strategyFlex.value
  dragInfo.value = {
    axis: 'y',
    startPos: e.clientY,
    containerSize,
    total,
    apply: (deltaRatio: number) => {
      const newStrategy = Math.max(0.1, Math.min(total - 0.1, startStrategy + deltaRatio))
      strategyFlex.value = newStrategy
      msgFlex.value = total - newStrategy
    },
  }
  window.addEventListener('mousemove', onSplitterMouseMove)
  window.addEventListener('mouseup', onSplitterMouseUp)
}

function onSplitterMouseMove(e: MouseEvent): void {
  const di = dragInfo.value
  if (!di) return
  const currentPos = di.axis === 'x' ? e.clientX : e.clientY
  const delta = currentPos - di.startPos
  const deltaRatio = (delta / di.containerSize) * di.total
  di.apply(deltaRatio)
}

function onSplitterMouseUp(): void {
  dragInfo.value = null
  window.removeEventListener('mousemove', onSplitterMouseMove)
  window.removeEventListener('mouseup', onSplitterMouseUp)
}

// === Splitter mousedown handlers ===
function onVSplitter2Down(e: MouseEvent): void {
  if (dashboardContent.value) startTwoPanelDrag(e, 'x', dashboardContent.value, leftFlex, rightFlex)
}
function onVSplitter1Down(e: MouseEvent): void {
  if (leftPanelEl.value) startTwoPanelDrag(e, 'y', leftPanelEl.value, positionFlex, bottomFlex)
}
function onHSplitterDown(e: MouseEvent): void {
  if (bottomPanelEl.value) startTwoPanelDrag(e, 'x', bottomPanelEl.value, fundFlex, orderFlex)
}

// === WebSocket lifecycle ===
// WS 连接/断开由 App.vue 全局管理，DashboardView 不再负责。
// 持仓 / 资金 / 委托三个面板消费交易数据：挂载即拉各自 REST 基线，卸载即停降级重试
// （store 是单例，无视图时不该产生流量）。
// 账户注册表同样在挂载时重拉：它是展示名的来源之一（配置镜像只覆盖在线网关的账户，
// 资金行只含在线账户，名字仍只能从注册表取；契约 rest §2.9.9）。
onMounted(() => {
  void positionsStore.init()
  void fundsStore.init()
  void ordersStore.init()
  void tdAccountsStore.init()
})

onUnmounted(() => {
  onSplitterMouseUp()
  positionsStore.dispose()
  fundsStore.dispose()
  ordersStore.dispose()
  tdAccountsStore.dispose()
})
</script>

<template>
  <div
    ref="dashboardContent"
    class="dashboard-content"
    :style="{ '--dashboard-left-fr': `${leftFlex}fr`, '--dashboard-right-fr': `${rightFlex}fr` }"
    >
      <!-- 演示数据横幅（issue #200）：首屏永久可见，与是否滚动 / 展开无关。
           只剩「策略」面板尚未接入真实链路（issue #6），横幅是读者第一眼就应看到的
           事实声明，不得改为可关闭 banner 或仅靠图注。
           已接入真实链路、因此不在横幅内的：行情、持仓（#249）、资金（#250）、
           委托（#523）、消息（ADR 0060）。
           仪表盘锁一屏高度，故压成单行紧凑条。 -->
      <div
        class="ds-alert ds-alert--warning dashboard-demo-banner"
        data-test="dashboard-demo-banner"
        role="status"
      >
        <span class="ds-alert__icon"><Icon name="Tips" :size="16" /></span>
        <span class="dashboard-demo-banner__text">
          <strong>演示数据</strong>：仅「策略」面板尚未接入真实链路，内容为虚构；「行情」「持仓」「资金」「委托」「消息」为实时数据。
        </span>
      </div>

      <!-- Left Panel -->
      <div ref="leftPanelEl" class="dashboard-left-panel">

        <!-- Position Monitor（#249：真实持仓；契约 rest §2.9.4 / 契约 webui-ws §2.5/§5） -->
        <div class="dashboard-panel dashboard-panel--position" :style="{ '--dashboard-panel-flex': `${positionFlex} 1 0%` }">
          <div class="dashboard-panel__hd">
            <span class="dashboard-panel__title">
              <span class="dashboard-panel__title-text">持仓</span>
              <!-- 数据日期（面板级）：行内「数据日期」列是权威来源；这里给整屏一眼可读的标记。
                   持仓行的 date 是各账户锚点日，可能早于当前交易日 —— 读者必须看得出这是旧快照。 -->
              <span
                v-if="positionDateLabel"
                data-test="position-date-label"
                class="dashboard-panel__meta"
              >{{ positionDateLabel }}</span>
            </span>
            <div class="dashboard-panel__tools">
              <div class="dashboard-pos-filter">
                <button
                  class="dashboard-pos-filter__trigger"
                  type="button"
                  :aria-expanded="positionFilterOpen"
                  aria-controls="dashboard-position-account-filter"
                  data-test="position-account-filter-trigger"
                  @click="positionFilterOpen = !positionFilterOpen"
                >{{ positionFilterLabel }}</button>
                <div v-if="positionFilterOpen" id="dashboard-position-account-filter" class="dashboard-pos-filter__panel">
                  <div class="dashboard-pos-filter__head">
                    <span class="dashboard-pos-filter__title">账户筛选</span>
                    <button
                      v-if="!positionsStore.allAccountsSelected"
                      class="dashboard-pos-filter__all"
                      type="button"
                      @click="selectAllPositionAccounts"
                    >全选</button>
                  </div>
                  <!-- 空文案的判据是**本列表的数据源** `accounts`（账户全集），不是面板态的
                       `positionHasAccounts`：后者并入 `onlineAccounts` 兜底，用它会让
                       「在线集合非空、账户全集尚未重建」的中间窗口渲染出一个空的选项列表。
                       那类中间窗口处于 `loading` 态（面板显示「加载中...」），因此不会与
                       面板的空态文案同时出现、不构成同一事实的相反说法。 -->
                  <p v-if="positionsStore.accounts.length === 0" class="dashboard-pos-filter__empty">暂无在线账户</p>
                  <div v-else data-test="position-account-filter" class="dashboard-pos-filter__list">
                    <label v-for="account in positionsStore.accounts" :key="account" class="ds-check">
                      <input
                        type="checkbox"
                        :checked="isPositionAccountSelected(account)"
                        :disabled="isLastPositionAccount(account)"
                        :aria-label="`筛选持仓账户 ${tdAccountsStore.displayName(account)}`"
                        :title="isLastPositionAccount(account) ? '至少保留一个账户；要显示全部请用「全选」' : ''"
                        @change="togglePositionAccount(account)"
                      >
                      <span class="ds-check__box"></span>
                      <span class="dashboard-pos-filter__label" :title="account">{{ tdAccountsStore.displayName(account) }}</span>
                    </label>
                  </div>
                </div>
              </div>
              <label class="ds-check dashboard-panel__check">
                <input v-model="showPositionDetail" type="checkbox" data-test="position-detail-toggle">
                <span class="ds-check__box"></span> 详情
              </label>
              <label class="ds-check dashboard-panel__check">
                <input v-model="hideMatchedPositions" type="checkbox" data-test="position-hide-matched">
                <span class="ds-check__box"></span> 隐藏匹配行
              </label>
              <!-- 聚合数颜色（#358 AC6）：`0/0` 不是「健康」的证明，成功色只在有持仓组时应用 -->
              <span
                data-test="position-aggregate"
                class="dashboard-panel__aggregate"
                :class="{ 'dashboard-panel__aggregate--positive': positionsStore.groups.length > 0 }"
                title="净仓非零行/全部行"
              >{{ positionAggregate }}</span>
            </div>
          </div>
          <!-- 降级提示条（契约 webui-ws §5 第 13 条：统一提示 + 自动退避重试，不用 0 冒充数据） -->
          <div
            v-if="!positionsStore.available"
            class="ds-alert ds-alert--warning dashboard-pos-degraded"
            role="status"
            data-test="position-degraded-banner"
          >
            <span class="ds-alert__icon"><Icon name="Tips" :size="14" /></span>
            <span>{{ positionsStore.degradedText }}</span>
          </div>
          <!-- 行情库不可用的**轻提示**（契约 rest §2.9.8）：只降精度、不降列表可用性。
               中性色、常驻可见——它表达的是「精度可能有偏差」，不是「持仓数据出问题」。 -->
          <div
            v-if="positionsStore.marketHintText"
            class="dashboard-pos-market-hint"
            role="status"
            data-test="position-market-hint"
          >
            <span class="ds-alert__icon"><Icon name="Tips" :size="14" /></span>
            <span>{{ positionsStore.marketHintText }}</span>
          </div>
          <!-- 未知态提示条（#358 AC2）：账户全集为空 = 无法确认持仓，不是「空仓」。
               中性色（不用 status 色族）：尚未配置账户也可能是初始态，染成告警色会让
               常绿告警失去意义（#358 拍板记录）。可见性靠措辞 + 面板级位置保证。 -->
          <div
            v-if="positionPanelState === 'no-accounts'"
            class="dashboard-pos-unknown"
            role="status"
            data-test="position-unknown-banner"
          >
            <span class="dashboard-pos-unknown__icon"><Icon name="Tips" :size="14" /></span>
            <span>{{ positionUnknownBanner }}</span>
          </div>
          <!-- 「无在线账户」提示条（#736 / ADR 0079 决策 1/2）：有已登记账户但当前都不在线 =
                实时视图确实没有可展示的账户。与未知条同位置、同中性色——它不是故障，只是
                账户未登录；措辞必须区分于「持仓未知」（排查网关）与「暂无持仓」（空仓）。 -->
          <div
            v-if="positionPanelState === 'no-online-accounts' && positionsStore.rows.length === 0"
            class="dashboard-pos-unknown"
            role="status"
            data-test="position-no-online-banner"
          >
            <span class="dashboard-pos-unknown__icon"><Icon name="Tips" :size="14" /></span>
            <span>{{ positionNoOnlineBanner }}</span>
          </div>
          <div v-if="positionsStore.truncated" class="dashboard-pos-truncated" role="status" data-test="position-truncated">
            持仓行数超过单次拉取上限，列表不完整；请用账户筛选缩小范围
          </div>
          <div v-if="positionsStore.error" class="dashboard-pos-error" role="alert">{{ positionsStore.error }}</div>
          <div class="auto-scroll">
            <table class="ds-table ds-table--dense dashboard-panel__table">
              <thead class="dashboard-panel__thead">
                <tr>
                  <th class="frozen frozen-last">合约代码</th>
                  <th>持仓差值</th>
                  <th>账户净仓</th>
                  <th>策略净仓</th>
                  <th>账户</th>
                  <th>数据日期</th>
                  <th v-for="name in strategyNames" :key="name" class="strategy-col">{{ name }}</th>
                  <template v-if="showPositionDetail">
                    <th v-for="name in positionDetailColumns" :key="name" class="position-detail-col">{{ name }}</th>
                  </template>
                  <!-- 行内「下单」入口：双击不可键盘化（#549 user story 18），除 tabindex+Enter 外
                       另给一个可被发现的按钮路径（票面「行内另有可发现的『下单』入口」） -->
                  <th v-if="isAdmin">操作</th>
                </tr>
              </thead>
              <tbody>
                <!-- 双击 / 选中后 Enter = 快速平仓预填（#554）。行本身不是控件，双击是便捷路径；
                     键盘等效由 tabindex + Enter 提供，另有无障碍按钮（行内「下单」）。 -->
                <!-- eslint-disable-next-line vuejs-accessibility/no-static-element-interactions -- 行不是控件：双击是便捷路径，键盘等效路径由 tabindex=0 + Enter 与行内「下单」按钮共同提供（#549 user story 18） -->
                <tr
                  v-for="group in visiblePositionGroups"
                  :key="group.key"
                  :data-account-id="group.account_id"
                  :tabindex="isAdmin ? 0 : undefined"
                  :title="isAdmin ? '双击或按 Enter 打开下单板（预填平仓单）' : undefined"
                  data-test="position-row"
                  @dblclick="openPositionOrderTicket(group)"
                  @keydown.enter.self="openPositionOrderTicket(group)"
                >
                  <td class="frozen frozen-last cell-text dashboard-panel__cell-strong">{{ group.instrument_id }}</td>
                  <!-- 策略维度持仓归属尚未建立（策略记账在策略进程内）：保留列位置显示占位，
                       不拿账户净仓冒充策略净仓（契约 strategy §「策略逻辑持仓」）。 -->
                  <td class="cell-num cell-muted" title="策略维度持仓归属尚未建立">—</td>
                  <td
                    class="cell-num"
                    :class="netVolumeCellClass(group)"
                    :title="netVolumeTitle(group)"
                    data-test="position-row-net"
                  >{{ netVolumeDisplay(group) }}</td>
                  <td class="cell-num cell-muted" title="策略维度持仓归属尚未建立">—</td>
                  <td class="cell-text cell-text--secondary" :title="group.account_id">{{ tdAccountsStore.displayName(group.account_id) }}</td>
                  <td class="cell-num cell-muted" data-test="position-row-date">{{ formatTdDate(group.date) }}</td>
                  <td v-for="name in strategyNames" :key="name" class="cell-num strategy-col" title="策略维度持仓归属尚未建立">—</td>
                  <template v-if="showPositionDetail">
                    <td
                      v-for="(text, index) in positionDetailTexts(group)"
                      :key="index"
                      class="cell-num position-detail-col"
                    >{{ text }}</td>
                  </template>
                  <td v-if="isAdmin" class="cell-center">
                    <button
                      type="button"
                      class="ds-btn ds-btn--ghost ds-btn--sm"
                      data-test="position-order-entry"
                      :aria-label="`对 ${group.instrument_id} 下单（预填平仓单）`"
                      title="打开下单板（预填平仓单）"
                      @click="openPositionOrderTicket(group)"
                    >下单</button>
                  </td>
                </tr>
                <!-- 空态：六态互斥（#358/#736）——降级 / 加载中 / 加载失败 / 无在线账户 / 持仓未知 / 暂无持仓。
                     原先 `v-if="!loading"` 把「加载中」分支变成死代码（tbody 空白），
                     且 error 态因 initialized 在 finally 里置 true 而落到「暂无持仓」——
                     两处都是把「无法确认」说成「没有」。状态判定统一由 tdPanelState 给出。 -->
                <tr v-if="visiblePositionGroups.length === 0">
                  <td :colspan="positionColumnCount" class="dashboard-pos-empty" data-test="position-empty">{{ positionEmptyText }}</td>
                </tr>
              </tbody>
            </table>
          </div>
        </div>

        <!-- Vertical Splitter 1 (Position / Bottom) -->
        <!-- eslint-disable-next-line vuejs-accessibility/no-static-element-interactions -- 拖拽把手，键盘等效交互走后续票 -->
        <div class="splitter-v v-splitter-1" @mousedown="onVSplitter1Down"></div>

        <!-- Bottom: Funds + Orders -->
        <div ref="bottomPanelEl" class="dashboard-bottom-panel" :style="{ '--dashboard-bottom-flex': `${bottomFlex} 1 0%` }">

          <!-- Funds（#250：真实资金卡；契约 rest §2.9.4 / 契约 webui-ws §2.5/§5） -->
          <div class="dashboard-panel dashboard-panel--fund" :style="{ '--dashboard-panel-flex': `${fundFlex} 1 0%` }">
            <div class="dashboard-panel__hd">
              <span class="dashboard-panel__title">
                <span class="dashboard-panel__title-text">资金</span>
                <!-- 面板级数据日期：行内「数据日期」列是权威来源；各账户锚点日可能不同，全部列出 -->
                <span
                  v-if="fundDateLabel"
                  data-test="fund-date-label"
                  class="dashboard-panel__meta"
                >{{ fundDateLabel }}</span>
              </span>
              <span data-test="fund-aggregate" class="dashboard-panel__aggregate" title="在线账户/资金行数">{{ fundAggregate }}</span>
            </div>
            <!-- 降级提示条（契约 webui-ws §5 第 13 条：统一提示 + 自动退避重试，不用 0 冒充数据） -->
            <div
              v-if="!fundsStore.available"
              class="ds-alert ds-alert--warning dashboard-fund-degraded"
              role="status"
              data-test="fund-degraded-banner"
            >
              <span class="ds-alert__icon"><Icon name="Tips" :size="14" /></span>
              <span>{{ fundsStore.degradedText }}</span>
            </div>
            <div v-if="fundsStore.error" class="dashboard-fund-error" role="alert" data-test="fund-error">{{ fundsStore.error }}</div>
            <!-- 未知态提示条（#358 AC2）：无已登记账户 = 无法确认资金，不是「暂无资金」。
                 中性色（不用 status 色族），理由同持仓面板未知态提示条。 -->
            <div
              v-if="fundPanelState === 'no-accounts'"
              class="dashboard-fund-unknown"
              role="status"
              data-test="fund-unknown-banner"
            >
              <span class="dashboard-fund-unknown__icon"><Icon name="Tips" :size="14" /></span>
              <span>{{ fundUnknownBanner }}</span>
            </div>
            <!-- 「无在线账户」提示条（#736 / ADR 0079 决策 1/2）：与持仓面板同口径 -->
            <div
              v-if="fundPanelState === 'no-online-accounts' && fundsStore.rows.length === 0"
              class="dashboard-fund-unknown"
              role="status"
              data-test="fund-no-online-banner"
            >
              <span class="dashboard-fund-unknown__icon"><Icon name="Tips" :size="14" /></span>
              <span>{{ fundNoOnlineBanner }}</span>
            </div>
            <div class="auto-scroll">
              <table class="ds-table ds-table--normal dashboard-panel__table">
                <thead class="dashboard-panel__thead">
                  <tr>
                    <th class="frozen frozen-last">账户</th>
                    <th>状态</th>
                    <th>权益</th>
                    <th>可用</th>
                    <th>冻结</th>
                    <th>保证金</th>
                    <th>手续费</th>
                    <th>可取</th>
                    <th>出入金</th>
                    <th>数据日期</th>
                    <th>操作</th>
                  </tr>
                </thead>
                <tbody>
                  <!-- 每个在线账户一行（含 has_data:false 的无记录账户）；无记录行的金额/日期显示占位，
                       title 说明原因——不用 0 冒充「无资金记录」（契约 webui-ws §5 第 13 条）。 -->
                  <tr
                    v-for="row in fundRowsView"
                    :key="row.account_id"
                    data-test="fund-row"
                    :data-account-id="row.account_id"
                    :title="row.has_data ? undefined : '该账户无资金记录'"
                  >
                    <td class="frozen frozen-last cell-text dashboard-panel__cell-strong" :title="row.account_id">{{ tdAccountsStore.displayName(row.account_id) }}</td>
                    <!-- 状态列 = 登录态（#509）：与交易账户页同一 StatusIndicator；
                         「在线/离线」不再作为界面词出现（它是登录态的另一种说法） -->
                    <td class="cell-center">
                      <StatusIndicator
                        :current="row.login.current"
                        :max="row.login.max"
                        :min="row.login.min"
                        :desc="row.login.desc"
                        :failed="row.login.failed"
                        :idle-text="row.login.idleText"
                        :mini="true"
                        loading-text="登录中"
                        done-text="已登录"
                        data-test="fund-status"
                      />
                      <!-- #790：本会话「结算单未确认」降级标记（契约 td-status §2.1/§2.4）——
                           两次结算确认尝试均无响应后继续登录链，会话照常可用但下单可能被拒。
                           与失败徽章独立：两者可同时出现，不能合成一个结论。 -->
                      <div
                        v-if="row.settlementUnconfirmed"
                        class="dashboard-fund-settlement-warn"
                        data-test="fund-settlement-unconfirmed"
                      >结算单未确认</div>
                    </td>
                    <td class="cell-num">{{ formatTdMoney(row.balance) }}</td>
                    <td class="cell-num">{{ formatTdMoney(row.available) }}</td>
                    <td class="cell-num">{{ formatTdMoney(row.frozen) }}</td>
                    <td class="cell-num">{{ formatTdMoney(row.margin) }}</td>
                    <td class="cell-num">{{ formatTdMoney(row.commission) }}</td>
                    <td class="cell-num">{{ formatTdMoney(row.withdraw_quota) }}</td>
                    <td class="cell-num">{{ formatDepositWithdraw(row.deposit, row.withdraw) }}</td>
                    <td class="cell-num cell-muted" data-test="fund-row-date">{{ row.has_data && row.date ? formatTdDate(row.date) : '—' }}</td>
                    <td class="cell-center">
                      <button
                        class="ds-btn ds-btn--ghost ds-btn--icon ds-btn--sm dashboard-fund-refresh"
                        type="button"
                        data-test="fund-refresh"
                        :data-pending="fundsStore.refreshPending[row.account_id] ? 'true' : undefined"
                        :disabled="!canRefreshFunds(row.account_id) || fundsStore.refreshPending[row.account_id]"
                        :title="!canRefreshFunds(row.account_id) ? '账户未在线，不可刷新' : (fundsStore.refreshPending[row.account_id] ? '刷新中…' : '刷新该账户资金')"
                        @click="onRefreshFunds(row.account_id)"
                      >
                        <Icon name="Refresh" :size="14" />
                      </button>
                    </td>
                  </tr>
                  <!-- 空态：六态互斥（#358/#736）——降级 / 加载中 / 加载失败 / 无在线账户 / 资金未知 / 暂无资金数据。
                       原先分两条规则（`!loading` 一条 + 兜底一条），语义正确但文案来源两处；
                       统一由 tdPanelState 给出，与持仓面板同一判定逻辑（契约 webui-ws §5 第 13 条）。 -->
                  <tr v-if="fundsStore.rows.length === 0">
                    <td colspan="11" class="dashboard-fund-empty" data-test="fund-empty">{{ fundEmptyText }}</td>
                  </tr>
                </tbody>
              </table>
            </div>
          </div>

          <!-- Horizontal Splitter (Funds / Orders) -->
          <!-- eslint-disable-next-line vuejs-accessibility/no-static-element-interactions -- 拖拽把手，键盘等效交互走后续票 -->
          <div class="splitter-h h-splitter" @mousedown="onHSplitterDown"></div>

          <!-- Orders -->
          <div class="dashboard-panel dashboard-panel--orders" :style="{ '--dashboard-panel-flex': `${orderFlex} 1 0%` }">
            <div class="dashboard-panel__hd">
              <span class="dashboard-panel__title">
                <span class="dashboard-panel__title-text">委托</span>
              </span>
              <div class="dashboard-panel__tools">
                <label class="ds-check dashboard-panel__check">
                  <input v-model="onlyPending" type="checkbox"><span class="ds-check__box"></span> 仅挂单
                </label>
                <span data-test="orders-aggregate" class="dashboard-panel__aggregate dashboard-panel__aggregate--clickable" title="点击切换 笔数/手数">{{ ordersAggregate }}</span>
              </div>
            </div>
            <!-- 降级提示条（契约 webui-ws §5 第 13 条：统一提示 + 自动退避重试，不用 0 冒充数据）。
                 委托面板与持仓/资金面板共用 tdPanelState 状态机（#530 M2）：REST 降级/失败时
                 不得把「无法确认」显示成「暂无委托」。 -->
            <div
              v-if="!ordersStore.available"
              class="ds-alert ds-alert--warning dashboard-pos-degraded"
              role="status"
              data-test="orders-degraded-banner"
            >
              <span class="ds-alert__icon"><Icon name="Tips" :size="14" /></span>
              <span>{{ ordersStore.degradedText }}</span>
            </div>
            <!-- 行情库不可用的轻提示（契约 rest §2.9.8）：只降精度，列表照常 -->
            <div
              v-if="ordersStore.marketHintText"
              class="dashboard-pos-market-hint"
              role="status"
              data-test="orders-market-hint"
            >
              <span class="ds-alert__icon"><Icon name="Tips" :size="14" /></span>
              <span>{{ ordersStore.marketHintText }}</span>
            </div>
            <div
              v-if="orderPanelState === 'no-accounts'"
              class="dashboard-pos-unknown"
              role="status"
              data-test="orders-unknown-banner"
            >
              <span class="dashboard-pos-unknown__icon"><Icon name="Tips" :size="14" /></span>
              <span>{{ orderUnknownBanner }}</span>
            </div>
            <!-- 「无在线账户」提示条（#736 / ADR 0079 决策 1/2）：与持仓/资金面板同口径 -->
            <div
              v-if="orderPanelState === 'no-online-accounts' && ordersStore.rows.length === 0"
              class="dashboard-pos-unknown"
              role="status"
              data-test="orders-no-online-banner"
            >
              <span class="dashboard-pos-unknown__icon"><Icon name="Tips" :size="14" /></span>
              <span>{{ orderNoOnlineBanner }}</span>
            </div>
            <div v-if="ordersStore.error" class="dashboard-pos-error" role="alert" data-test="orders-error">
              {{ ordersStore.error }}
            </div>
            <div class="auto-scroll">
              <table class="ds-table ds-table--dense dashboard-panel__table--stretch">
                <thead class="dashboard-panel__thead">
                  <tr>
                    <th class="frozen frozen-last">合约</th>
                    <th>来源</th>
                    <th>账户</th>
                    <th>买卖</th>
                    <th>已成/总</th>
                    <th>价格</th>
                    <th>均价</th>
                    <th>时间</th>
                    <th>状态</th>
                    <!-- 行内「撤单」入口（仅 admin，且仅非终态行）：双击不可键盘化，因此除 tabindex+Enter
                         外另给一个可被发现的操作列（票面「行内另有可发现的『撤单』入口」）。终态行的这一格
                         留空（#788：这四个状态已无可执行动作，给入口等于开一个无事可做的窗口）。 -->
                    <th v-if="canCancel">操作</th>
                  </tr>
                </thead>
                <tbody>
                  <!-- 双击 = 撤单对话框（#556）。行不是控件，双击是便捷路径；键盘等效 =
                       tabindex + Enter，另由行内「撤单」按钮提供可发现入口。打开语义由
                       useOrderCancelDialog 唯一持有（本面板是当前唯一入口）。
                       #788：终态行（AllTraded / Cancelled / Rejected / PartTradedCancelled）不给任何
                       入口——不渲染按钮、不加 tabindex/title，双击与 Enter 也不打开窗口；Unknown 等
                       其余不可撤状态照常打开并说明原因。 -->
                  <!-- eslint-disable-next-line vuejs-accessibility/no-static-element-interactions -- 行不是控件：双击是便捷路径，键盘等效路径由 tabindex=0 + Enter 与行内「撤单」按钮共同提供（#549 user story 18） -->
                  <tr
                    v-for="ord in visibleOrderRows"
                    :key="ord.orderId"
                    :class="ord.rowClass"
                    :tabindex="canCancel && ord.openable ? 0 : undefined"
                    :title="canCancel && ord.openable ? '双击或按 Enter 撤单' : undefined"
                    data-test="dashboard-order-row"
                    @dblclick="ord.openable && openCancelDialog(ord.orderId)"
                    @keydown.enter.self="ord.openable && openCancelDialog(ord.orderId)"
                  >
                    <td class="frozen frozen-last cell-text dashboard-panel__cell-strong">
                      <span class="order-status-icon" :class="`order-status-icon--${ord.icon}`">{{ ord.icon === 'filled' ? '✓' : ord.icon === 'cancelled' ? '✗' : ord.icon === 'rejected' ? '✗' : '◷' }}</span>
                      {{ ord.contract }}
                    </td>
                    <td class="cell-text cell-text--secondary">{{ ord.source }}</td>
                    <td class="cell-text cell-text--secondary">{{ ord.account }}</td>
                    <td class="cell-text" :class="ord.direction === 'buy' ? 'trade-buy' : ord.direction === 'sell' ? 'trade-sell' : 'cell-muted'">{{ ord.direction === 'buy' ? '买入' : ord.direction === 'sell' ? '卖出' : '—' }}</td>
                    <td class="cell-num">{{ ord.filled }}</td>
                    <td class="cell-num">{{ ord.price }}</td>
                    <td class="cell-num" :class="ord.avgPrice === '—' ? 'cell-muted' : 'cell-inherit'">{{ ord.avgPrice }}</td>
                    <td class="cell-num">{{ ord.time }}</td>
                    <td class="cell-text">
                      <span v-if="ord.tagClass" class="ds-tag dashboard-panel__tag" :class="ord.tagClass">{{ ord.tagText }}</span>
                      <span v-else class="ds-tag dashboard-panel__tag dashboard-panel__tag--muted">{{ ord.tagText }}</span>
                    </td>
                    <td v-if="canCancel" class="cell-center">
                      <button
                        v-if="ord.openable"
                        type="button"
                        class="ds-btn ds-btn--ghost ds-btn--sm dashboard-order-cancel"
                        data-test="dashboard-order-cancel-entry"
                        :aria-label="`撤单 ${ord.contract}（委托号 ${ord.orderId}）`"
                        title="打开撤单对话框"
                        @click.stop="openCancelDialog(ord.orderId)"
                      >撤单</button>
                    </td>
                  </tr>
                  <!-- 空态：六态互斥（降级 / 加载中 / 加载失败 / 无在线账户 / 委托未知 / 暂无委托），
                       与持仓/资金面板同一判定逻辑；不显示假数据（#530 M2）。 -->
                  <tr v-if="visibleOrderRows.length === 0">
                    <td :colspan="canCancel ? 10 : 9" class="cell-muted cell-center" data-test="orders-empty">
                      {{ orderEmptySlotText }}
                    </td>
                  </tr>
                </tbody>
              </table>
            </div>

            <!-- 撤单对话框（#556）：目标行按 order_id 从 store 现查，因此撤单结果经 WS 推送
                 到达时这里自动更新。打开判据（终态不给入口）在 composable 与模板里共用同一份。 -->
            <CancelOrderDialog
              :order="cancelDialog.selectedOrder.value"
              @close="cancelDialog.close()"
            />
          </div>
        </div>
      </div>

      <!-- Vertical Splitter 2 (Left / Right) -->
      <!-- eslint-disable-next-line vuejs-accessibility/no-static-element-interactions -- 拖拽把手，键盘等效交互走后续票 -->
      <div class="splitter-v v-splitter-main" @mousedown="onVSplitter2Down"></div>

      <!-- Right Panel -->
      <div ref="rightPanelEl" class="dashboard-right-panel">

        <!-- Market Sources -->
        <div class="dashboard-panel dashboard-panel--market" :style="{ '--dashboard-panel-flex': `${marketFlex} 1 0%` }">
          <div class="dashboard-panel__hd">
            <span class="dashboard-panel__title-text">行情</span>
            <span class="dashboard-panel__aggregate" title="已登录行情源/总行情源">{{ marketOnlineCount }}/{{ marketTotalCount }}</span>
          </div>
          <div class="auto-scroll">
            <div
              v-for="(src, idx) in marketSourcesStore.sources" :key="src.source_name"
              class="dashboard-panel__row"
              :class="{ 'dashboard-panel__row--divided': idx > 0 }"
            >
              <div class="dashboard-panel__row-body">
                <div class="dashboard-panel__row-title">{{ src.display_name }}</div>
                <div class="dashboard-panel__row-sub">
                  {{ src.source_name }} · 订阅 {{ src.subscribeCount }}/{{ src.subscribeTotal }}
                  <span
                    v-if="marketProcessStateText(src.process_state)"
                    class="dashboard-panel__row-state"
                    :style="{ color: processStateColor(src.process_state) }"
                  >· {{ marketProcessStateText(src.process_state) }}</span>
                </div>
              </div>
              <StatusIndicator :current="src.progressView.current" :max="src.progressView.max" :min="src.progressView.min" :desc="src.progressView.desc" :mini="true" idle-text="未登录" loading-text="登录中" done-text="已登录" />
            </div>
          </div>
        </div>

        <!-- Splitter (Market / Strategy) -->
        <!-- eslint-disable-next-line vuejs-accessibility/no-static-element-interactions -- 拖拽把手，键盘等效交互走后续票 -->
        <div class="splitter-h market-strategy-splitter" @mousedown="startMarketDrag"></div>

        <!-- Strategy List -->
        <div class="dashboard-panel dashboard-panel--strategy" :style="{ '--dashboard-panel-flex': `${strategyFlex} 1 0%` }">
          <div class="dashboard-panel__hd">
            <span class="dashboard-panel__title">
              <span class="dashboard-panel__title-text">策略</span>
              <span class="ds-tag ds-tag--warning dashboard-panel__tag" data-test="dashboard-demo-tag">演示</span>
            </span>
            <span data-test="strategy-aggregate" class="dashboard-panel__aggregate" title="正常运行策略/总策略数">{{ strategyAggregate }}</span>
          </div>
          <div class="auto-scroll">
            <div
              v-for="(strat, idx) in strategyList" :key="strat.id"
              class="dashboard-panel__row"
              :class="{ 'dashboard-panel__row--divided-bottom': idx < strategyList.length - 1 }"
            >
              <div class="dashboard-panel__row-body">
                <div class="dashboard-panel__row-title">{{ strat.name }}</div>
                <div class="dashboard-panel__row-sub">{{ strat.id }} · {{ strat.lang }}</div>
              </div>
              <span class="ds-tag dashboard-panel__tag dashboard-panel__tag--fixed" :class="strat.running ? 'ds-tag--success' : 'ds-tag--danger'">{{ strat.running ? '运行中' : '已停止' }}</span>
            </div>
            <div class="dashboard-panel__footer" data-test="strategy-footer">{{ strategyFooter }}</div>
          </div>
        </div>

        <!-- Splitter (Strategy / Messages) -->
        <!-- eslint-disable-next-line vuejs-accessibility/no-static-element-interactions -- 拖拽把手，键盘等效交互走后续票 -->
        <div class="splitter-h strategy-msg-splitter" @mousedown="startStrategyMsgDrag"></div>

        <!-- Messages -->
        <div class="dashboard-panel dashboard-panel--messages" :style="{ '--dashboard-panel-flex': `${msgFlex} 1 0%` }">
          <div class="dashboard-panel__hd">
            <span class="dashboard-panel__title">
              <span class="dashboard-panel__title-text">消息</span>
              <!-- 未读数（ADR 0060 决策 6）：有未读时显示，点击面板即视为已读 -->
              <span
                v-if="notifyStore.unreadCount > 0"
                class="ds-tag ds-tag--danger dashboard-panel__tag"
                data-test="dashboard-notify-unread"
              >{{ notifyStore.unreadCount }} 条新</span>
            </span>
            <button
              type="button"
              class="dashboard-panel__link-btn"
              title="全部标为已读"
              data-test="dashboard-notify-read-all"
              @click="notifyStore.markAllRead()"
            >全部已读</button>
          </div>
          <div class="auto-scroll">
            <div
              v-for="(msg, idx) in notifyRows" :key="msg.id"
              class="dashboard-panel__msg-row"
              :class="{ 'dashboard-panel__row--divided-bottom': idx < notifyRows.length - 1 }"
            >
              <span class="msg-level-icon" :class="`msg-level-icon--${msg.level}`"></span>
              <div class="dashboard-panel__msg-body">
                <div class="dashboard-panel__msg-text">
                  {{ msg.message }}
                  <span v-if="msg.count > 1" class="dashboard-panel__msg-count">×{{ msg.count }}</span>
                </div>
                <div class="dashboard-panel__msg-meta">
                  {{ relativeTime(msg.timestamp) }}<template v-if="msg.source"> · {{ msg.source }}</template>
                </div>
              </div>
            </div>
            <!-- 空态：无通知时不显示假数据 -->
            <div v-if="notifyRows.length === 0" class="dashboard-panel__msg-row" data-test="dashboard-notify-empty">
              <span class="dashboard-panel__msg-body">
                <div class="dashboard-panel__msg-text dashboard-panel__tag--muted">暂无消息</div>
              </span>
            </div>
          </div>
        </div>
      </div>
    </div>
</template>

<style scoped>
/* 资金行「结算单未确认」降级标记（#790）：warning 语义色，与失败徽章（error 语义）区分 */
.dashboard-fund-settlement-warn {
  margin-top: var(--spacer-2);
  font-size: var(--body-xs-font-size);
  color: var(--status-warning-default);
}
</style>
