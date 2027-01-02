<script setup lang="ts">
import { ref, computed, onMounted, onUnmounted, type Ref, type StyleValue } from 'vue'
import StatusIndicator from '@/components/shared/StatusIndicator.vue'
import Icon from '@/components/shared/Icon.vue'
import { processStateText, processStateColor } from '@/composables/useProcessState'
import { strategyStateDisplay, strategyStateTagClass } from '@/composables/strategyState'
import { useStrategyConsole } from '@/composables/useStrategyConsole'
import { TD_POSITION_DETAIL_COLUMNS } from '@/composables/tdPositionView'
import {
  filterVisiblePositionRows,
  mergeDashboardPositionRows,
  systemAlertsEvalState,
  type DashboardPositionRow,
} from '@/composables/dashboardPositionRows'
import {
  tdPanelEmptyText,
  tdPanelNoOnlineBannerText,
  tdPanelState,
  tdPanelUnknownBannerText,
  type TdPanelState,
} from '@/composables/tdPanelState'
import { formatDepositWithdraw, formatTdMoney } from '@/composables/tdFundView'
import {
  TD_ACCOUNT_STATUS_NO_DATA,
  isTdAccountReady,
  tdAccountStatusView,
  type TdAccountStatusView,
} from '@/composables/tdAccountSession'
import { formatAgeAgo } from '@/composables/format'
import {
  formatTdAvgPrice,
  formatTdPrice,
  formatTdTime,
  tdDirectionColorClass,
  tdDirectionText,
  tdOrderStatusText,
} from '@/composables/tdOrderView'
import { closePrefillFromPosition } from '@/composables/orderTicket'
import { isCancelDialogOpenable } from '@/composables/orderCancel'
import { useOrderCancelDialog } from '@/composables/useOrderCancelDialog'
import { useOrderTicket } from '@/composables/useOrderTicket'
import { useMarketSourcesStore } from '@/stores/marketSources'
import { useTdPositionsStore } from '@/stores/tdPositions'
import { useSystemAlertsStore } from '@/stores/systemAlerts'
import { useTdTradingAccountsStore } from '@/stores/tdTradingAccounts'
import { useTdAccountsStore } from '@/stores/tdAccounts'
import { useTdOrdersStore } from '@/stores/tdOrders'
import { useStrategiesStore } from '@/stores/strategies'
import { useAuthStore } from '@/stores/auth'
import { useNotifyStore, type NotifyItem } from '@/stores/notify'
import CancelOrderDialog from '@/components/trading/CancelOrderDialog.vue'
import TdColumnSettingsDialog from '@/components/trading/TdColumnSettingsDialog.vue'
import ColumnResizeHandle from '@/components/shared/ColumnResizeHandle.vue'
import SortableColumnHeader from '@/components/shared/SortableColumnHeader.vue'
import TableTextCell from '@/components/shared/TableTextCell.vue'
import { notifyMetaText } from '@/composables/notifyMeta'
import {
  notifyCanExpand, notifyDisplayMessage, notifyExpandLabel, notifyRecentItems, notifyRecentSummary,
} from '@/composables/notifyRecent'
import { useTableColumnState } from '@/composables/useTableColumnState'
import {
  SORT_HEADER_EXTRA_WIDTH,
  enumSortValue,
  numberSortValue,
  serverRowSortQuery,
  textSortValue,
  timeSortValue,
  useTableRowSort,
  watchRowSortChange,
} from '@/composables/useTableRowSort'
import type { TableRowSortValue } from '@/composables/useTableRowSort'
import { frozenColumnOffsetStyle, frozenColumnOffsets } from '@/composables/frozenColumns'
import { createSyncedTableColumnStateAdapter } from '@/composables/tableColumnStateSync'
import { useTdColumnSettings } from '@/composables/tdListTab'
import type { TdListColumn } from '@/composables/tdListTab'
import { statusIndicatorState, statusIndicatorText } from '@/composables/statusIndicatorText'
import {
  COLUMN_WIDTH_OVERRIDE_MAX,
  COLUMN_WIDTH_OVERRIDE_MIN,
  DASHBOARD_CORE_COLUMN_CELL_FONT,
  columnTextTruncated,
} from '@/composables/columnWidthEngine'
import type { ColumnCellText, ColumnWidthMetadata } from '@/composables/columnWidthEngine'
import type { TdOrderRow } from '@/types/generated'
import type { StrategyItem, TdTradingAccountRow } from '@/types/api'

/**
 * 仪表盘表格列描述（#1122）：在共享 `TdListColumn` 上补表头专用类。
 *
 * `className` 用于数据单元格（对齐 / 强调 / 操作列钩子）；表头保持 dashboard.css 的既有
 * 左对齐，只有需要按列隐藏的「操作」列额外带 `dashboard-panel__op-col`。
 * 列顺序 / 显隐 / 宽度全部由 `useTableColumnState` 裁决，表头与数据单元格同一份来源
 * （`columnStyleOf` / `cellStyle`），本视图不持久化第二份列状态。
 */
interface DashboardColumn extends TdListColumn, Pick<ColumnWidthMetadata, 'cellFont'> {
  /** 表头附加类（不把数据单元格的对齐类带进表头） */
  headerClassName?: string
}

const marketSourcesStore = useMarketSourcesStore()
const positionsStore = useTdPositionsStore()
/** 后台评估载荷镜像（#1128；契约 webui-ws §2.6）：只读 `payload`，不重算 */
const systemAlertsStore = useSystemAlertsStore()
const fundsStore = useTdTradingAccountsStore()
const tdAccountsStore = useTdAccountsStore()
const authStore = useAuthStore()
const strategiesStore = useStrategiesStore()
/** 策略控制台入口接缝（#1007；浮窗宿主 / 历史由 #1010 接管本状态，实时订阅由 #1012 落地） */
const strategyConsole = useStrategyConsole()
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

// === 持仓面板：真实数据（#249，契约 rest §2.9.4 / 契约 webui-ws §2.5/§5）===
// 面板接的是 `stores/tdPositions`（REST 基线 + WS 绝对态增量 + 降级退避）。
// 一行 = (account_id, instrument_id)（用户确认口径）：契约行是 (account, instrument,
// direction) 三元组，面板按合约分组，默认显示轧差后的账户净仓，多/空明细进可定制列（#1177）。
//
// #1128：策略净仓 / 持仓差值接 `system_alerts.positions`（契约 webui-ws §2.6 / §5 第 25 条）——
// 行集合 = 实际持仓分组 ∪ 评估条目（按 (account_id, instrument_id) 稳定排序），仅策略单边
// （无实际分组）生成合成行；前端只渲染、不重算。评估未到达 / 未就绪 / 条目缺失 / status=unknown
// 时两列显示 `—`（不拿 0 冒充、不宣称匹配）；逐策略动态列已随 #1007 删除。

/**
 * 合成行可见账户（#1128）：全选 → `null`（全部合成行可见）；否则按当前生效账户过滤。
 * 实际持仓分组行不受此过滤（保持服务端筛选语义）。
 */
const syntheticVisibleAccounts = computed<ReadonlySet<string> | null>(() => (
  positionsStore.allAccountsSelected ? null : new Set(positionsStore.effectiveAccounts)
))

/** 持仓表行集合（#1128）：实际分组 ∪ 评估条目；账户筛选作用于合成行，隐藏匹配前 */
const positionRows = computed<DashboardPositionRow[]>(() => mergeDashboardPositionRows(
  positionsStore.groups,
  systemAlertsStore.payload,
  syntheticVisibleAccounts.value,
))

/** 策略评估状态（#1128）：面板附注与 `data-position-eval-state` 共用同一判据 */
const positionEvalState = computed(() => systemAlertsEvalState(systemAlertsStore.payload))

/** 持仓面板策略附注（#1128）：不再显示过时的「当前无策略归属数据」 */
const positionStrategyNote = computed<string>(() => {
  const state = positionEvalState.value
  if (state === 'pending') return '策略评估结果尚未到达'
  if (state === 'not-ready') return '持仓评估数据未就绪'
  return '策略净仓来自后台评估'
})

/**
 * 面板行数（聚合数用）：一行 = 一个 (账户, 合约)（#1128 起含策略单边合成行）。
 * 无合成行时与既有 `groups` 口径/输出逐字一致。
 */
const positionAggregate = computed(() => {
  const rows = positionRows.value
  const total = rows.length
  if (total === 0) return '0/0'
  // 净仓非零行：实际行沿用 `group.netVolume`，合成行用评估 `actual_net`（不可判定 null 不计）
  const netted = rows.filter(row => row.accountNetValue !== null && row.accountNetValue !== 0).length
  return `${netted}/${total}`
})

/**
 * 「隐藏匹配行」勾选框（#1128 口径）：
 * - 实际行保留既有语义 —— 隐藏**账户净仓为零**的行（多空锁仓 / 已全平仍残留今昨明细的行），
 *   但未知方向行净仓恒为 0 却**不得**隐藏（#367 用户故事 9）；
 * - 合成行仅隐藏 `diffState === 'matched'` 的行，mismatch / unknown / unknown-direction 保留。
 * 聚合数始终按全部行（隐藏前）计算，因此勾选不会让分母跳动。
 */
const hideMatchedPositions = ref(false)

const visiblePositionRows = computed<DashboardPositionRow[]>(() => (
  filterVisiblePositionRows(positionRows.value, hideMatchedPositions.value)
))

// === 持仓表列定制（#1177；ADR 0095 / 契约 rest §4「列定制」/ DESIGN「Dashboard column customization」）===
// 列定义是持仓表表头、数据行、列宽的唯一来源：
// - 13 个可调列 = 「账户」列 + 12 个多空持仓列（顺序/标签与 `TD_POSITION_DETAIL_COLUMNS` 一一对应）；
// - 12 个多空列默认隐藏（`defaultVisible: false`），账户列默认可见；
// - 固定核心列（合约代码 / 持仓差值 / 账户净仓 / 策略净仓，及将来动态策略列）与管理员「操作」列
//   在模板里硬编码，不进对话框、不可隐藏 / 调整列顺序；13 列只在核心列之后、操作列之前重排；
//   #1231 起 4 个固定核心列通过 `fixedCoreColumns` 纳入同一共享列宽引擎（自适应 / 覆盖 /
//   本地持久化 / 重置），并作为冻结前两列（合约代码 / 持仓差值）带动态偏移；
// - 顺序 / 显隐走 useTableColumnState（#859 适配器：按用户跨设备同步），列宽只留本地；
// - 列宽接入共享列宽引擎（#1175）：按表头 + 已加载持仓行（`positionRows`，含被「隐藏匹配行」
//   隐藏的行）测宽并夹 64–640px；超 640px 截断省略 + title 全文；拖拽 / 键盘覆盖 64–1200px；
//   双击手柄清该列覆盖回到自适应。「恢复默认」toast 撤销复用共享胶水 useTdColumnSettings。

/**
 * 12 个多空持仓列的 key（顺序必须与 `TD_POSITION_DETAIL_COLUMNS` / `row.detailTexts` 下标一致；
 * 两处同序由 #1177 DashboardView.spec 的 12 格取值断言逐列钉住，改序错配会直接红）。
 */
const POSITION_DETAIL_KEYS = [
  'longTotal', 'longToday', 'longYesterday', 'longFrozen', 'longOpenPrice', 'longPrice',
  'shortTotal', 'shortToday', 'shortYesterday', 'shortFrozen', 'shortOpenPrice', 'shortPrice',
] as const

/** 持仓表 13 个可调列：账户在前，随后多 6 列与空 6 列（12 个多空列默认隐藏） */
const POSITION_COLUMNS: readonly DashboardColumn[] = [
  {
    key: 'account',
    label: '账户',
    className: 'cell-text cell-text--secondary',
    kind: 'code',
    extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
  },
  ...TD_POSITION_DETAIL_COLUMNS.map((label, index): DashboardColumn => {
    const key = POSITION_DETAIL_KEYS[index]!
    return {
      key,
      label,
      className: 'cell-num position-detail-col',
      headerClassName: 'position-detail-col',
      kind: key.endsWith('Price') ? 'real' : 'integer',
      defaultVisible: false,
      extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
    }
  }),
]

/**
 * 持仓表 4 个固定核心列（#1231）：顺序固定，硬编码渲染在可调 13 列之前；不进列设置、
 * 不可隐藏 / 调整列顺序（可参与行排序），但通过 `fixedCoreColumns` 纳入共享列宽引擎（自适应 / 覆盖 / 本地持久化 /
 * 重置）。前两列同时 sticky（合约代码 `frozen`；持仓差值 `frozen frozen-last` + 动态 left
 * 偏移 = 首列引擎宽度）。
 */
const POSITION_INSTRUMENT_COLUMN: DashboardColumn = {
  key: 'instrument',
  label: '合约代码',
  className: 'cell-text dashboard-panel__cell-strong',
  kind: 'code',
  cellFont: DASHBOARD_CORE_COLUMN_CELL_FONT,
  extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
}
const POSITION_DIFF_COLUMN: DashboardColumn = {
  key: 'diff',
  label: '持仓差值',
  className: 'cell-num',
  kind: 'integer',
  extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
}
const POSITION_ACCOUNT_NET_COLUMN: DashboardColumn = {
  key: 'accountNet',
  label: '账户净仓',
  className: 'cell-num',
  kind: 'integer',
  extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
}
const POSITION_STRATEGY_NET_COLUMN: DashboardColumn = {
  key: 'strategyNet',
  label: '策略净仓',
  className: 'cell-num',
  kind: 'integer',
  extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
}
const POSITION_CORE_COLUMNS: readonly DashboardColumn[] = [
  POSITION_INSTRUMENT_COLUMN,
  POSITION_DIFF_COLUMN,
  POSITION_ACCOUNT_NET_COLUMN,
  POSITION_STRATEGY_NET_COLUMN,
]
/** 冻结前两列（渲染顺序）：首列偏移 0px，次列偏移 = 首列当前引擎宽度 */
const POSITION_FROZEN_CORE_COLUMNS: readonly DashboardColumn[] = [
  POSITION_INSTRUMENT_COLUMN,
  POSITION_DIFF_COLUMN,
]

/** 持仓明细 key → `detailTexts` 下标（未知 key 返回 -1） */
function positionDetailIndex(key: string): number {
  return (POSITION_DETAIL_KEYS as readonly string[]).indexOf(key)
}

/**
 * 持仓单元格展示文本（与模板逐字一致；列宽测量与截断 title 共用同一份）。
 * #1231：覆盖 4 个固定核心列；差值列带预警图标时给测量占位（`✕` + 空格保守覆盖 12px 图标盒
 * + gap，参考委托 `orderCellMeasureText` 的既有做法）。
 */
function positionCellText(row: DashboardPositionRow, column: DashboardColumn): ColumnCellText {
  switch (column.key) {
    case 'instrument':
      return row.instrument_id
    case 'diff':
      return row.diffWarning ? [row.diffText, `✕ ${row.diffText}`] : row.diffText
    case 'accountNet':
      return row.accountNetText
    case 'strategyNet':
      return row.strategyNetText
    case 'account':
      return tdAccountsStore.displayName(row.account_id)
    default: {
      const index = positionDetailIndex(column.key)
      return index >= 0 ? (row.detailTexts[index] ?? '') : ''
    }
  }
}

// === 持仓表行排序（#1369；契约 rest §4「行排序」）===
// 可排序列 = 固定核心 4 列 + 可调 13 列（含默认隐藏的 12 多空列：隐藏只影响渲染，排序状态仍保留）；
// 管理员「操作」列不可排（不进 sortableKeys，无入口、无 aria-sort）。行集合取「隐藏匹配行」过滤后的
// 可见行，再按当前值实时排序；未开启排序时原样返回可见行（默认行序不变）。同值恒按合并键
// `account|instrument` 升序 tie-break（降序时也不反转）。

/** 12 个多空列 → 方向明细字段（与 `POSITION_DETAIL_KEYS` / `TD_POSITION_DETAIL_COLUMNS` 逐项对应） */
type PositionSideSortField =
  | 'volume' | 'today_volume' | 'yd_volume' | 'frozen_volume' | 'open_price' | 'price'
const POSITION_DETAIL_SORT_FIELDS: Readonly<Record<string, PositionSideSortField>> = {
  longTotal: 'volume', longToday: 'today_volume', longYesterday: 'yd_volume',
  longFrozen: 'frozen_volume', longOpenPrice: 'open_price', longPrice: 'price',
  shortTotal: 'volume', shortToday: 'today_volume', shortYesterday: 'yd_volume',
  shortFrozen: 'frozen_volume', shortOpenPrice: 'open_price', shortPrice: 'price',
}

/** 持仓表可排序列：4 核心 + 13 可调（含默认隐藏的 12 多空列）；「操作」列不在其中 */
const POSITION_SORTABLE_KEYS: readonly string[] = [
  ...POSITION_CORE_COLUMNS.map(column => column.key),
  ...POSITION_COLUMNS.map(column => column.key),
]

/**
 * 持仓列排序值（口径见 #1369）：
 * - 文本：合约代码 / 账户展示名（与显示同源，改名即时生效）；
 * - 差值：评估不可判定（unknown / unknown-direction）按空值，否则 `entry.position_diff`；
 * - 账户净仓：实际行取 `group.netVolume`（未知方向显示「未知」按空值），合成行取 `accountNetValue`；
 * - 策略净仓：`entry` 存在且非 `status=unknown` 时取 `entry.strategy_net`，否则空值；
 * - 12 多空列：对应 `group.long/short` 的方向字段，合成行（无分组）或该方向缺失按空值；
 * - 未知 key 兜底空文本（不抛、不抖动）。
 */
function positionSortValue(row: DashboardPositionRow, key: string): TableRowSortValue {
  switch (key) {
    case 'instrument':
      return textSortValue(row.instrument_id)
    case 'account':
      return textSortValue(tdAccountsStore.displayName(row.account_id))
    case 'diff':
      return numberSortValue(
        row.diffState === 'unknown' || row.diffState === 'unknown-direction'
          ? null
          : row.entry?.position_diff ?? null,
      )
    case 'accountNet':
      if (row.kind === 'synthetic') return numberSortValue(row.accountNetValue)
      return numberSortValue(
        row.group?.hasUnknownDirection ? null : row.group?.netVolume ?? null,
      )
    case 'strategyNet':
      return numberSortValue(
        row.entry !== null && row.entry.status !== 'unknown' ? row.entry.strategy_net : null,
      )
    default: {
      const field = POSITION_DETAIL_SORT_FIELDS[key]
      if (field === undefined) return textSortValue(null)
      const side = key.startsWith('long') ? row.group?.long : row.group?.short
      return numberSortValue(side ? side[field] ?? null : null)
    }
  }
}

const positionRowSort = useTableRowSort<DashboardPositionRow>({
  pageId: 'dashboard:positions',
  sortableKeys: POSITION_SORTABLE_KEYS,
  rows: () => visiblePositionRows.value,
  valueOf: positionSortValue,
  tieBreakOf: row => row.key,
})

/** 持仓表实际渲染行序：未开启排序时即 `visiblePositionRows`（原数组，默认序不变） */
const sortedVisiblePositionRows = computed<readonly DashboardPositionRow[]>(
  () => positionRowSort.sortedRows.value,
)

/**
 * 持仓表列状态（页面标识 dashboard:positions；与交易数据页、仪表盘资金 / 委托表偏好互不干扰）。
 * #1231：4 个固定核心列经 `fixedCoreColumns` 纳入同一份 `widths` 状态（自适应 / 覆盖 / hydrate /
 * 本地持久化），但不进 `orderedColumns` / `visibleColumns` / 列设置对话框。
 */
const positionColumnState = useTableColumnState<DashboardColumn, DashboardPositionRow>({
  pageId: 'dashboard:positions',
  columns: POSITION_COLUMNS,
  fixedCoreColumns: POSITION_CORE_COLUMNS,
  adapter: createSyncedTableColumnStateAdapter(),
  loadedRows: positionRows,
  cellText: positionCellText,
})

const {
  orderedColumns: orderedPositionColumns,
  visibleColumns: visiblePositionColumns,
  visibleKeys: visiblePositionKeys,
  narrowHiddenKeys: narrowHiddenPositionKeys,
  columnWidthOf: positionColumnWidthOf,
  columnStyleOf: positionColumnStyleOf,
  cellStyle: positionCellStyle,
  hasWidthOverrides: positionHasWidthOverrides,
  startColumnResize: startPositionColumnResize,
  nudgeColumnWidth: nudgePositionColumnWidth,
  resetColumnWidth: resetPositionColumnWidth,
  resetColumnWidths: resetPositionColumnWidths,
  disposeColumnWidths: disposePositionColumnWidths,
  moveColumnUp: movePositionColumnUp,
  moveColumnDown: movePositionColumnDown,
  toggleColumnVisible: togglePositionColumnVisible,
} = positionColumnState

/**
 * 核心列冻结偏移（#1231）：按渲染顺序取冻结前两列当前引擎宽度，首列 0px、次列 = 首列宽。
 * 用 computed 保证随自适应测量 / 拖拽 / 键盘覆盖立即更新（与表头 / 数据格 width 同源）。
 */
const positionFrozenOffsets = computed<number[]>(() => frozenColumnOffsets(
  POSITION_FROZEN_CORE_COLUMNS.map(column => positionColumnWidthOf(column)),
))

/** 核心列表头 / 数据格内联样式：列宽来自共享引擎；冻结列另绑 `--frozen-column-offset` */
function positionCoreColumnStyle(column: DashboardColumn): StyleValue[] {
  const styles: StyleValue[] = [positionColumnStyleOf(column)]
  const frozenIndex = POSITION_FROZEN_CORE_COLUMNS.indexOf(column)
  if (frozenIndex >= 0) {
    styles.push(frozenColumnOffsetStyle(positionFrozenOffsets.value[frozenIndex] ?? 0))
  }
  return styles
}

/**
 * 核心列单元格 `title`（#1231）：差值列恒为 `row.diffTitle`（在模板里直接绑定，一字不改）；
 * 合约代码仅在文本截断时给全文（未截断不给，保留行级 title）；账户净仓 / 策略净仓截断时给
 * 全文、未截断时保留行模型既有 title（空则不给）。截断判定与模板渲染同一份引擎宽度。
 */
function positionCoreCellTitle(row: DashboardPositionRow, column: DashboardColumn): string | undefined {
  if (column.key === 'instrument') {
    return columnTextTruncated(row.instrument_id, positionColumnWidthOf(column), { column })
      ? cellTitleText(row.instrument_id)
      : undefined
  }
  if (column.key === 'accountNet') {
    return columnTextTruncated(row.accountNetText, positionColumnWidthOf(column), { column })
      ? cellTitleText(row.accountNetText)
      : (row.accountNetTitle || undefined)
  }
  if (column.key === 'strategyNet') {
    return columnTextTruncated(row.strategyNetText, positionColumnWidthOf(column), { column })
      ? cellTitleText(row.strategyNetText)
      : (row.strategyNetTitle || undefined)
  }
  return undefined
}

/**
 * 持仓单元格 `title`：账户列恒为 `account_id`（ADR 0056 / #470 AC3：id 留在 title，不换成
 * 展示名，与资金表同口径）；其它列仅在文本被截断时给全文（未截断不给，避免压掉行级 title）。
 */
function positionCellTitle(row: DashboardPositionRow, column: DashboardColumn): string | undefined {
  if (column.key === 'account') return row.account_id
  const text = positionCellText(row, column)
  return columnTextTruncated(text, positionColumnWidthOf(column), { column }) ? cellTitleText(text) : undefined
}

/** 持仓数据单元格类：列声明类 + 合成行明细格弱化（账户格不 muted，保留旧行为） */
function positionCellClasses(row: DashboardPositionRow, column: DashboardColumn): (string | false)[] {
  return [column.className, row.kind === 'synthetic' && column.key !== 'account' ? 'cell-muted' : '']
}

/** 可调列表头类：`dashboard-panel__th` 是共享列宽手柄的定位锚点（核心列在模板里硬编码同类） */
function positionHeadClasses(column: DashboardColumn): (string | undefined)[] {
  return ['dashboard-panel__th', column.headerClassName]
}

const { columnSettingsOpen: positionColumnSettingsOpen, restoreColumnDefaults: restorePositionColumnDefaults } =
  useTdColumnSettings(positionColumnState)

/**
 * 空态行的 colspan：固定核心列（`POSITION_CORE_COLUMNS`，合约代码 / 持仓差值 / 账户净仓 /
 * 策略净仓）+ 当前可见可调列（账户 + 多空持仓列）+ 管理员「操作」列；全隐藏时保底 1
 * （colspan=0 非法）。核心列数只从列定义取，不写死第二份数字。
 */
const positionColumnCount = computed(() => Math.max(
  1,
  POSITION_CORE_COLUMNS.length + visiblePositionColumns.value.length + (isAdmin.value ? 1 : 0),
))

/**
 * 双击持仓行 → 下单板（#554）：**只预填、不自动提交**（票面明确）。
 *
 * 预填规则在纯函数 `closePrefillFromPosition`（方向取净仓反向、手数取绝对值、开平为平仓、
 * 价格留空；净仓为 0/锁仓退化为新建单）。这里传的是面板口径的净仓 `group.netVolume`——
 * 与用户在这一行看到的「账户净仓」是同一个数，避免「双击后的手数」与「屏幕上的净仓」对不上。
 *
 * 仅 admin 且仅实际持仓行（#549 user story 41 / #1128）：普通用户看不到下单入口；合成行
 * 没有实际持仓分组，不参与预填。服务端仍是权威边界（403）。
 */
function openPositionOrderTicket(row: DashboardPositionRow): void {
  if (!isAdmin.value || row.group === null) return
  ticket.openWith(closePrefillFromPosition({
    account_id: row.group.account_id,
    instrument_id: row.group.instrument_id,
    net_volume: row.group.netVolume,
  }))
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

// === 资金面板：真实数据（#250，契约 rest §2.9.1/§2.9.4 / 契约 webui-ws §2.5/§5）===
// 面板接的是 `stores/tdTradingAccounts`（REST 基线 + WS 绝对态增量 + 降级退避）。
// 一行 = 仪表盘账户范围内的一个账户（#792 / ADR 0079 Amend：含未登录 / 网关进程未运行的
// 账户——有最后资金快照或 `has_data:false` 占位行）；登出 / 断线不清行，只弱化样式。
//
// 金额一律用 `formatTdMoney`：null（无记录/不可用）显示占位「—」，绝不用 0 冒充。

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
 * 账户当前是否在线（Ready）——离线行弱化与资金标题行批量刷新可刷新账户的**唯一**判据
 * （#792 / ADR 0079 Amend）。状态镜像优先（登出 / 断线经 WS 状态帧立即反映），缺失时回落各 store 的 REST
 * 信封 `online_accounts`（首屏 / 快照未到的降级路径）；推导在
 * `composables/tdAccountSession.isTdAccountReady`，视图不另写一份。
 */
function isAccountReady(accountId: string, envelopeOnlineAccounts: readonly string[]): boolean {
  return isTdAccountReady(accountId, tdAccountsStore.statuses, envelopeOnlineAccounts)
}

/**
 * 资金行 + 登录态 + 在线判据：模板一处取全（`cells[1]` = StatusIndicator；标题行批量刷新
 * 的可刷新账户判据与离线行弱化都读 `ready`）。`settlementUnconfirmed` 是本会话「结算单未确认」降级标记
 * （#790，契约 td-status §2.1/§2.4），与失败徽章独立——别把两者混成同一格结论。
 */
const fundRowsView = computed<FundPanelRow[]>(() => fundsStore.rows.map(row => ({
  ...row,
  login: fundStatusById.value.get(row.account_id) ?? TD_ACCOUNT_STATUS_NO_DATA,
  settlementUnconfirmed: fundSettlementUnconfirmedById.value.has(row.account_id),
  ready: isAccountReady(row.account_id, fundsStore.onlineAccounts),
})))

/** 标题栏聚合数：在线（Ready）账户 / 全部账户（无行时 0/0，不拿在线集合冒充分母） */
const fundAggregate = computed<string>(() => (
  fundsStore.totalAccounts === 0
    ? '0/0'
    : `${fundRowsView.value.filter(row => row.ready).length}/${fundsStore.totalAccounts}`
))

// === 资金表列定制（#1122；契约 rest §4「列定制」/ DESIGN「Dashboard column customization」）===
// 列定义是表头、数据行、列宽的唯一来源；顺序 / 显隐走 useTableColumnState（#859 适配器：
// 顺序与显隐按用户跨设备同步、列宽只留本地），「恢复默认」的 toast 撤销复用共享胶水
// useTdColumnSettings（与交易数据页同一份，不另写）。
// #1175 起列宽接入共享列宽引擎：默认宽度按「表头 + 已加载资金行（含 has_data:false 占位行）」
// 测量并夹 64–640px；超过 640px 截断省略 + title 全文；拖拽 / 键盘覆盖 64–1200px；双击手柄
// 清除该列覆盖回到自适应。`cellText` 与模板逐字一致（账户展示名 / status 文案 / 金额）。
// #1121 起资金表没有行内「操作」列；#1232 起「账户」移出可调列，成为固定核心首列（不进列设置、
// 不可隐藏 / 调整列顺序（可参与行排序）、始终冻结，经 `fixedCoreColumns` 纳入共享列宽引擎），可调列 8 列。

/** 资金面板行视图模型（store 行 + 登录态 + 结算单未确认标记 + 在线判据；见 `fundRowsView`） */
interface FundPanelRow extends TdTradingAccountRow {
  login: TdAccountStatusView
  settlementUnconfirmed: boolean
  ready: boolean
}

/** 单元格全文（截断时给 td title）：数组按行用空格连接（状态列 = 状态文案 + 警告文案） */
function cellTitleText(text: ColumnCellText): string {
  return typeof text === 'string' ? text : text.join(' ')
}

/**
 * 资金「状态」列展示文案：与 `StatusIndicator` **共用同一份**状态判定 / 文案推导
 * （`composables/statusIndicatorText`，参数与模板传给组件的 props 逐项对应）。
 * 只用于列宽测量与截断 title，实际渲染仍是 StatusIndicator 组件。
 */
function fundStatusText(login: TdAccountStatusView): string {
  return statusIndicatorText({
    current: login.current,
    max: login.max,
    min: login.min,
    desc: login.desc,
    idleText: login.idleText,
    loadingText: '登录中',
    doneText: '已登录',
    failedText: '失败',
    failed: login.failed,
  })
}

/** 资金单元格展示文本（与模板逐字一致；状态列含「结算单未确认」第二行时返回数组按行取最宽） */
function fundCellText(row: FundPanelRow, column: DashboardColumn): ColumnCellText {
  switch (column.key) {
    case 'fundAccount':
      return tdAccountsStore.displayName(row.account_id)
    case 'status': {
      const status = fundStatusText(row.login)
      return row.settlementUnconfirmed ? [status, '结算单未确认'] : status
    }
    case 'balance':
      return formatTdMoney(row.balance)
    case 'available':
      return formatTdMoney(row.available)
    case 'frozen':
      return formatTdMoney(row.frozen)
    case 'margin':
      return formatTdMoney(row.margin)
    case 'commission':
      return formatTdMoney(row.commission)
    case 'withdraw':
      return formatTdMoney(row.withdraw_quota)
    case 'flow':
      return formatDepositWithdraw(row.deposit, row.withdraw)
    default:
      return ''
  }
}

/**
 * 资金表固定核心首列（#1232）：key 用新 `fundAccount` 而非旧可调列 `account`——旧持久化状态
 * 里的 `account` 必须在 order / visible / widths 三处都按既有「未知列忽略」规则丢弃
 * （沿用旧 key 会让 normalize 的 widths 集合保留旧 `widths.account`）。不进列设置、不可隐藏 /
 * 排序、始终冻结（单列冻结 → left 回退 0，不绑 `--frozen-column-offset`），但经
 * `fixedCoreColumns` 纳入共享列宽引擎（自适应 / 覆盖 / 本地持久化 / 重置）。
 */
const FUND_CORE_COLUMN: DashboardColumn = {
  key: 'fundAccount',
  label: '账户',
  className: 'cell-text dashboard-panel__cell-strong',
  kind: 'code',
  cellFont: DASHBOARD_CORE_COLUMN_CELL_FONT,
  extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
}
const FUND_CORE_COLUMNS: readonly DashboardColumn[] = [FUND_CORE_COLUMN]

/** 资金表可调列（默认顺序 = 声明顺序；label 即表头文本，列宽按内容 + 显式 minWidth 计算） */
const FUND_COLUMNS: readonly DashboardColumn[] = [
  // 状态列渲染 `StatusIndicator`（mini 徽章约 42px，loading 进度条 48px）：显式 minWidth
  // 是唯一列最小宽来源（列类型不参与宽度），保证控件不被挤压。
  {
    key: 'status',
    label: '状态',
    className: 'cell-center',
    kind: 'integer',
    minWidth: 64,
    extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
  },
  {
    key: 'balance', label: '权益', className: 'cell-num', kind: 'real',
    extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
  },
  {
    key: 'available', label: '可用', className: 'cell-num', kind: 'real',
    extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
  },
  {
    key: 'frozen', label: '冻结', className: 'cell-num', kind: 'real',
    extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
  },
  {
    key: 'margin', label: '保证金', className: 'cell-num', kind: 'real',
    extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
  },
  {
    key: 'commission', label: '手续费', className: 'cell-num', kind: 'real',
    extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
  },
  {
    key: 'withdraw', label: '可取', className: 'cell-num', kind: 'real',
    extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
  },
  {
    key: 'flow', label: '出入金', className: 'cell-num', kind: 'text',
    extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
  },
]

// === 资金表行排序（#1369；契约 rest §4「行排序」）===
// 可排序列 = 固定核心首列「账户」+ 可调 8 列（资金表无操作列）；行集合 = `fundRowsView`
// （账户范围每账户一行，含 has_data:false 占位行），WS/基线更新即按当前值实时重排；
// 同值恒按 `account_id` 升序 tie-break（降序时也不反转）。

/**
 * 资金状态列排序序（**状态机定义序**，不是展示文案字典序）：未启动 / 未登录（idle）→
 * 不确定进度（indeterminate）→ 登录中（loading）→ 已登录（done）→ 失败（failed）。
 */
const FUND_STATUS_SORT_ORDER = ['idle', 'indeterminate', 'loading', 'done', 'failed'] as const

/** 资金表可排序列：核心首列 `fundAccount` + 可调 8 列 */
const FUND_SORTABLE_KEYS: readonly string[] = [
  FUND_CORE_COLUMN.key,
  ...FUND_COLUMNS.map(column => column.key),
]

/**
 * 资金列排序值（口径见 #1369）：
 * - 账户：展示名（与显示同源，改名即时生效）；
 * - 状态：登录态经 `statusIndicatorState` 按定义序枚举；
 * - 金额列：`has_data:false` 的占位行与 null 值按空值（占位「—」升序最前、降序最后），
 *   数值按数值而不是格式化字符串；
 * - 出入金：与显示同源的 `formatDepositWithdraw` 文本，占位行按空值；
 * - 未知 key 兜底空文本。
 */
function fundSortValue(row: FundPanelRow, key: string): TableRowSortValue {
  switch (key) {
    case 'fundAccount':
      return textSortValue(tdAccountsStore.displayName(row.account_id))
    case 'status':
      return enumSortValue(statusIndicatorState(row.login), FUND_STATUS_SORT_ORDER)
    case 'balance':
      return numberSortValue(row.has_data ? row.balance : null)
    case 'available':
      return numberSortValue(row.has_data ? row.available : null)
    case 'frozen':
      return numberSortValue(row.has_data ? row.frozen : null)
    case 'margin':
      return numberSortValue(row.has_data ? row.margin : null)
    case 'commission':
      return numberSortValue(row.has_data ? row.commission : null)
    case 'withdraw':
      return numberSortValue(row.has_data ? row.withdraw_quota : null)
    case 'flow':
      return textSortValue(
        row.has_data ? formatDepositWithdraw(row.deposit, row.withdraw) : null,
      )
    default:
      return textSortValue(null)
  }
}

const fundRowSort = useTableRowSort<FundPanelRow>({
  pageId: 'dashboard:funds',
  sortableKeys: FUND_SORTABLE_KEYS,
  rows: () => fundRowsView.value,
  valueOf: fundSortValue,
  tieBreakOf: row => row.account_id,
})

/** 资金表实际渲染行序：未开启排序时即 `fundRowsView`（原数组，默认序不变） */
const sortedFundRows = computed<readonly FundPanelRow[]>(() => fundRowSort.sortedRows.value)

/** 资金表列状态（页面标识 dashboard:funds；与交易数据页四表、委托表的偏好互不干扰） */
const fundColumnState = useTableColumnState<DashboardColumn, FundPanelRow>({
  pageId: 'dashboard:funds',
  columns: FUND_COLUMNS,
  fixedCoreColumns: FUND_CORE_COLUMNS,
  adapter: createSyncedTableColumnStateAdapter(),
  loadedRows: fundRowsView,
  cellText: fundCellText,
})

const {
  orderedColumns: orderedFundColumns,
  visibleColumns: visibleFundColumns,
  visibleKeys: visibleFundKeys,
  narrowHiddenKeys: narrowHiddenFundKeys,
  columnWidthOf: fundColumnWidthOf,
  columnStyleOf: fundColumnStyleOf,
  cellStyle: fundCellStyle,
  hasWidthOverrides: fundHasWidthOverrides,
  startColumnResize: startFundColumnResize,
  nudgeColumnWidth: nudgeFundColumnWidth,
  resetColumnWidth: resetFundColumnWidth,
  resetColumnWidths: resetFundColumnWidths,
  disposeColumnWidths: disposeFundColumnWidths,
  moveColumnUp: moveFundColumnUp,
  moveColumnDown: moveFundColumnDown,
  toggleColumnVisible: toggleFundColumnVisible,
} = fundColumnState

/**
 * 资金单元格 `title`：固定核心首列「账户」恒为 `account_id`（ADR 0056 / #470 AC3：id 留在
 * title，不换成展示名；空不给 title，避免空串 title 属性）；其它列仅在文本被截断时给全文
 * （未截断不给 title，避免压掉行级 title / 无谓悬停）。
 */
function fundCellTitle(row: FundPanelRow, column: DashboardColumn): string | undefined {
  if (column.key === 'fundAccount') return row.account_id || undefined
  const text = fundCellText(row, column)
  return columnTextTruncated(text, fundColumnWidthOf(column), { column }) ? cellTitleText(text) : undefined
}

const { columnSettingsOpen: fundColumnSettingsOpen, restoreColumnDefaults: restoreFundColumnDefaults } =
  useTdColumnSettings(fundColumnState)

/**
 * 空态行 colspan = 固定核心列（`FUND_CORE_COLUMNS`，账户）+ 当前可见可调列；可调列全隐藏
 * 时仍有核心列，保底 1（colspan=0 非法）。核心列数只从列定义取，不写死第二份数字。
 */
const fundEmptyColspan = computed(() => Math.max(
  1,
  FUND_CORE_COLUMNS.length + visibleFundColumns.value.length,
))

/**
 * 仪表盘三表（资金 / 委托 / 持仓）共用的列设置入口 / 面板文案（#1122 / #1177）：
 * - 入口可访问名与交易数据页「列」按钮（TdExportToolbar）一致；
 * - 面板引导文案不含交易数据页的「导出始终包含全部列」承诺——仪表盘三表没有导出。
 */
const COLUMN_SETTINGS_ARIA_LABEL = '列设置：显示与顺序'
const DASHBOARD_COLUMN_SETTINGS_INTRO = '勾选决定显示哪些列，用上移 / 下移调整顺序；修改立即生效。'

/**
 * 可调列表头类：列宽手柄锚点 `dashboard-panel__th` + 列声明的表头类（#1232：委托 / 资金两表
 * 不再做动态首列冻结，冻结只属于硬编码在前的固定核心首列，可调列永不 sticky）。
 */
function columnHeadClasses(
  column: DashboardColumn,
): (string | false | undefined)[] {
  return [
    'dashboard-panel__th',
    column.headerClassName,
  ]
}

// === 交易面板空态状态机（#358，契约 webui-ws §5 第 13 条；#736 增「无在线账户」态）===
// 评审实测（2026-11-18 仪表盘评审 P0-1）：`/api/td/accounts` 回 available:false 而
// `/api/td/positions` 回 available:true + items:[] 时，屏幕渲染成「暂无持仓 + 绿 0/0」——
// 「无法确认数据」被说成「空仓正常」。判定抽到 `composables/tdPanelState` 纯函数里，
// 持仓/资金/委托三个面板消费同一个状态机（六态互斥，优先级 degraded → loading → error →
// no-online-accounts → no-accounts → empty）；三个 store 的公共字段映射收敛在 panelStateOf
// （同一事实只有一处）。
//
// 「账户全集」的取法（各面板按其 store 的账户真相源）：
// - 持仓：`accounts`（在线集合 ∪ 行内 account_id；#792 起行可属于离线账户）；
// - 资金：`rows`（仪表盘账户范围每账户一行，含 has_data:false 占位行，契约 rest §2.9.4）；
// - 委托：`rows`（有委托行即已知账户）/ `onlineAccounts`（无行但有在线账户 = 已知空数据）。
// 三者都并入 `onlineAccounts`：信封声明有在线账户时，即使行集为空也是「已知账户，无数据」。
// 这个兜底在稳态下是冗余的（store 保证账户全集 ⊇ 在线集合），保留是为了覆盖基线翻页的
// 中间窗口——`loadBaseline` 逐页 await 期间先写 `onlineAccounts`、翻完才重建账户全集，
// 那一瞬「在线集合非空而账户全集还是空的」确实成立。
//
// #792 / ADR 0079 Amend：仪表盘账户口径 = 账户注册表 ∪ 配置镜像 ∩ 已注册交易网关进程，
// 持仓 / 资金展示该范围内账户的最后快照（含未登录 / 网关进程未运行账户），因此**不再产生**
// `no-online-accounts` 态（有已登记账户就至少是「已知账户、暂无数据」，不能落进「账户未知」）。
// 委托维持在线口径（未登录即清空），`no-online-accounts` 现在只服务委托面板——持仓 / 资金向
// `tdPanelState` 传 `hasOnlineAccounts: undefined`。

/**
 * 账户注册表是否已知且非空：委托面板 `no-online-accounts` 判定的必要前提（ADR 0079 决策 1）；
 * #792 起也是持仓 / 资金「账户范围已知 → 空态说『暂无』而不是『未知』」的依据。
 */
const hasRegisteredAccounts = computed<boolean>(
  () => tdAccountsStore.available && tdAccountsStore.registry.length > 0,
)

/**
 * 持仓面板是否已知账户：行集非空**或**账户全集非空**或**注册表已知非空。
 * #792：账户范围已知但无行 = 正常「暂无持仓」；只有连账户集合都不知道才是「持仓未知」。
 */
const positionHasAccounts = computed<boolean>(
  () => positionsStore.rows.length > 0
    || positionRows.value.length > 0
    || positionsStore.accounts.length > 0
    || positionsStore.onlineAccounts.length > 0
    || hasRegisteredAccounts.value,
)

/** 资金面板是否已知账户（行集 / 在线集合 / 注册表任一非空；理由同持仓） */
const fundHasAccounts = computed<boolean>(
  () => fundsStore.rows.length > 0
    || fundsStore.onlineAccounts.length > 0
    || hasRegisteredAccounts.value,
)

/** 三个列表 store 在「空态判定」上的公共字段（持仓/资金/委托同形） */
interface TdPanelStateSource {
  available: boolean
  loading: boolean
  initialized: boolean
  error: string | null
}

/**
 * store 字段 → 六态状态机的唯一映射（避免三份逐字同构的 computed）。
 *
 * `hasOnlineAccounts` 传 `undefined` = 不提供该事实、不产生 `no-online-accounts` 态：
 * #792 起只有委托面板传它（委托维持在线口径），持仓 / 资金展示离线快照。
 */
function panelStateOf(
  source: TdPanelStateSource,
  hasAccounts: boolean,
  hasOnlineAccounts: boolean | undefined,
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
  () => panelStateOf(positionsStore, positionHasAccounts.value, undefined),
)

/** 资金面板空态状态（同上；#792 起不再产生「无在线账户」态，离线行照常展示） */
const fundPanelState = computed<TdPanelState>(
  () => panelStateOf(fundsStore, fundHasAccounts.value, undefined),
)

/** 持仓空态槽位文案（降级 / 加载中 / 加载失败 / 持仓未知 / 暂无持仓；#792 起不再进入「无在线账户」态） */
const positionEmptyText = computed<string>(() => tdPanelEmptyText(positionPanelState.value, 'position'))

/** 资金空态槽位文案（同上，资金口径；#792 起不再进入「无在线账户」态） */
const fundEmptyText = computed<string>(() => tdPanelEmptyText(fundPanelState.value, 'fund'))

/** 持仓未知态提示条文案（no-accounts 时渲染，中性色） */
const positionUnknownBanner = computed<string>(() => tdPanelUnknownBannerText('position'))

/** 资金未知态提示条文案（同上） */
const fundUnknownBanner = computed<string>(() => tdPanelUnknownBannerText('fund'))

/**
 * 资金标题行批量刷新（#1121；契约 rest §2.9.11 / 契约 webui-ws §5 第 15 条）。
 *
 * 标题行「刷新全部在线账户」只对仪表盘账户范围内在线（Ready）的账户逐个调用**单账户**
 * 刷新端点 `POST /api/td/trading_accounts/{account_id}/refresh`——**不调用 `refresh_all`**
 * （批量端点只属于交易数据页资金 tab，且仅当前交易日可用）。离线账户跳过；每账户 pending
 * 与 3 秒超时沿用 `tdTradingAccounts` store 的既有语义（同账户新 seq / 3s 超时 / 失败清除）。
 * 任一账户 pending（含刷新后转离线的账户，直到同账户新 seq / 3s 超时 / 失败清除）时标题
 * 按钮显示等待态并防重复触发。
 */
const fundRefreshableAccounts = computed<string[]>(() => (
  fundRowsView.value.filter(row => row.ready).map(row => row.account_id)
))

/** 任一账户刷新在途：标题按钮等待态与防重复触发的唯一判据 */
const fundRefreshPending = computed<boolean>(() => (
  Object.values(fundsStore.refreshPending).some(Boolean)
))

/** 标题按钮 title：pending 等待态 / 无可刷新账户 / 可刷新 */
const fundRefreshAllTitle = computed<string>(() => (
  fundRefreshPending.value
    ? '刷新中…'
    : (fundRefreshableAccounts.value.length === 0 ? '没有在线的可刷新账户' : '刷新全部在线账户资金')
))

/** 标题行批量刷新：逐账户 fire-and-forget；pending 由 store 管理（同账户新 seq / 3s 超时） */
function onRefreshAllFunds(): void {
  if (fundRefreshPending.value || fundRefreshableAccounts.value.length === 0) return
  for (const accountId of fundRefreshableAccounts.value) {
    void fundsStore.refreshAccount(accountId)
  }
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
  /** 账户 ID 原值（`account` 展示名称的悬停 title；空则不给 title） */
  accountId: string
  /** 账户展示名称（空回落账户 ID；无 account_id 保留占位） */
  account: string
  direction: TdOrderRow['direction']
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

// === 委托表列定制（#1122；契约 rest §4「列定制」/ DESIGN「Dashboard column customization」）===
// 列定义是表头、数据行、列宽的唯一来源。「操作」列在 canCancel（仅 admin）时进入**可用列
// 集合**（DESIGN：`操作` column participates as an available column when it appears dynamically
// under canCancel）——列状态对象的 columns 是响应式来源，角色变化时自动收敛：操作列出现 →
// 追加到生效顺序末尾并默认可见；消失 → 从 order / visible / widths 丢弃（不写存储、不上行）。
// 委托表与资金表各自的页面标识互不干扰，也不影响交易数据页四表偏好。
// #1175 起列宽接入共享列宽引擎：`loadedRows` = `orderRows`（**不是** `visibleOrderRows`——不随
// 「仅挂单」过滤抖动，虚拟/过滤表只按已加载行集合测量）；`cellText` 与模板逐字一致。
// #1232：「合约」移出可调列，成为固定核心首列（不进列设置、不可隐藏 / 调整列顺序、始终冻结；
// 经 `fixedCoreColumns` 纳入共享列宽引擎）；可调列为剩余 8 列 + admin 时的「操作」列，
// 两表都不再做动态首列冻结（冻结只属于固定核心首列）。

/** 委托面板行视图模型（契约行 → 表格展示串；`orderRows` 逐行投影，见下） */
function projectOrderRow(row: TdOrderRow): OrderPanelRow {
  const visual = orderStatusVisual(row.status)
  return {
    orderId: row.order_id,
    contract: row.instrument_id || PLACEHOLDER,
    icon: visual.icon,
    source: row.strategy_id || PLACEHOLDER,
    accountId: row.account_id,
    account: row.account_id ? tdAccountsStore.displayName(row.account_id) : PLACEHOLDER,
    // 方向保留契约原始枚举（Long/Short/Net/Unknown）：文案与颜色类各自由单源纯函数给出
    // （tdDirectionText / tdDirectionColorClass，#792——本视图不再自建 buy/sell/none 映射）
    direction: row.direction,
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
}

/** 委托状态图标字形（模板与列宽测量共用一份，`order-status-icon` 盒宽 12px） */
function orderStatusIconGlyph(icon: OrderPanelRow['icon']): string {
  return icon === 'filled' ? '✓' : icon === 'cancelled' || icon === 'rejected' ? '✗' : '◷'
}

/** 委托单元格展示文本（与模板逐字一致；操作列 = 按钮文案「撤单」） */
function orderCellText(ord: OrderPanelRow, column: DashboardColumn): ColumnCellText {
  switch (column.key) {
    case 'orderContract':
      return ord.contract
    case 'source':
      return ord.source
    case 'account':
      return ord.account
    case 'direction':
      return tdDirectionText(ord.direction)
    case 'filled':
      return ord.filled
    case 'price':
      return ord.price
    case 'avgPrice':
      return ord.avgPrice
    case 'time':
      return ord.time
    case 'status':
      return ord.tagText
    case 'action':
      return '撤单'
    default:
      return ''
  }
}

/**
 * 委托列宽测量 / 截断判定用文本：与模板渲染内容逐字对应。
 *
 * 「合约」列单元格实际是 `order-status-icon`（CSS 固定 12px 盒）+ 空格 + 合约文本；测量时
 * 用「字形 + 两个空格」保守覆盖图标盒 + 15px 字体的空格（`✓`/`✗`/`◷` 均为非 ASCII → 估算
 * 13px + 2×8px，浏览器 canvas 也 ≥ 实测图标 + 空格宽），避免窄覆盖后
 * 实际已省略却判成未截断而漏给 `title`（#1175 审查 finding；#1232 起核心首列不可移出）。
 */
function orderCellMeasureText(ord: OrderPanelRow, column: DashboardColumn): ColumnCellText {
  if (column.key === 'orderContract') return `${orderStatusIconGlyph(ord.icon)}  ${ord.contract}`
  return orderCellText(ord, column)
}

/**
 * 委托表固定核心首列（#1232）：key 用新 `orderContract` 而非旧可调列 `contract`——旧持久化
 * 状态里的 `contract` 必须在 order / visible / widths 三处都按既有「未知列忽略」规则丢弃
 * （沿用旧 key 会让 normalize 的 widths 集合保留旧 `widths.contract`）。固定核心首列硬编码
 * 渲染在可调列之前，不进列设置、不可隐藏 / 调整列顺序、始终冻结（单列冻结 → left 回退 0，不绑
 * `--frozen-column-offset`），经 `fixedCoreColumns` 纳入共享列宽引擎。
 */
const ORDER_CORE_COLUMN: DashboardColumn = {
  key: 'orderContract',
  label: '合约',
  className: 'cell-text dashboard-panel__cell-strong',
  kind: 'code',
  cellFont: DASHBOARD_CORE_COLUMN_CELL_FONT,
  extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
}
const ORDER_CORE_COLUMNS: readonly DashboardColumn[] = [ORDER_CORE_COLUMN]

/** 委托表可调静态列（默认顺序 = 声明顺序；`操作` 列按 canCancel 动态追加在末尾）。
 * 可排数据列的列元数据带 `extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH`（共享排序按钮右内边距
 * 12px 计入默认列宽，保证「声明宽 == 渲染宽」；#1371 起委托表接入行排序）；「操作」列不可排、
 * 不带该预留。 */
const ORDER_COLUMNS: readonly DashboardColumn[] = [
  {
    key: 'source', label: '策略ID', className: 'cell-text cell-text--secondary', kind: 'text',
    extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
  },
  {
    key: 'account', label: '账户', className: 'cell-text cell-text--secondary', kind: 'code',
    extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
  },
  {
    key: 'direction', label: '买卖', className: 'cell-text', kind: 'integer',
    extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
  },
  {
    key: 'filled', label: '已成/总', className: 'cell-num', kind: 'integer',
    extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
  },
  {
    key: 'price', label: '价格', className: 'cell-num', kind: 'real',
    extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
  },
  {
    key: 'avgPrice', label: '均价', className: 'cell-num', kind: 'real',
    extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
  },
  {
    key: 'time', label: '时间', className: 'cell-num', kind: 'time',
    extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
  },
  // 状态列渲染 `.ds-tag` 药丸（10px 字号 + 6px 左右内边距）：短状态也需保留药丸宽度，
  // 显式 minWidth 是唯一列最小宽来源（列类型不参与宽度）。
  {
    key: 'status', label: '状态', className: 'cell-text', kind: 'integer', minWidth: 64,
    extraHeaderWidth: SORT_HEADER_EXTRA_WIDTH,
  },
]

/** 「操作」列（行内撤单入口；仅 admin 时进入可用列集合，表头 / 数据单元格同带 op-col 钩子） */
const ORDER_ACTION_COLUMN: DashboardColumn = {
  key: 'action',
  label: '操作',
  className: 'cell-center dashboard-panel__op-col',
  headerClassName: 'dashboard-panel__op-col',
  kind: 'integer',
  // 「撤单」按钮（`ds-btn--sm` 约 44px）：显式 minWidth 是唯一列最小宽来源（列类型不参与宽度），
  // 保证按钮不被挤压。
  minWidth: 64,
}

/** 当前可用列集合：静态 8 列 + 仅 admin 时的「操作」列（响应式来源，见文件头 #1122 注释） */
const orderColumns = computed<readonly DashboardColumn[]>(() => (
  canCancel.value ? [...ORDER_COLUMNS, ORDER_ACTION_COLUMN] : ORDER_COLUMNS
))

// === 委托表行排序（#1371；契约 rest §2.9.2 / §4「行排序」）===
// 可排序列 = 固定核心「合约」+ 8 个可调数据列（隐藏列也计入 sortableKeys：隐藏只影响渲染，
// 排序状态仍保留）；管理员「操作」列不可排（不进 sortableKeys，无入口、无 aria-sort）。
//
// 仪表盘委托是**服务端排序窗口**：开启排序时首页请求携带共享 `serverRowSortQuery` 映射出的
// `sort`/`dir`（列 key → 服务端白名单字段见 `ORDER_SORT_FIELDS`），服务端返回排序后的前 200 条
// （不是对已加载默认窗口做窗口内排序）；取消排序 → 请求不带 `sort`/`dir` 回默认序。
//
// 实时重排：本地比较器语义与服务端 rest §2.9.2 同源（数值按数值、文本按码点、枚举定义序、
// 时间按交易日内秒、空值最小、同值 `order_id` 数值升序 tie-break），所以 WS 更新触发的重排
// 与服务器排序口径一致：排序键未变的行不移动（只更新单元格），键变化的行即时归位；新委托经
// WS 到达后按当前排序规则进入对应位置。展示恒取当前序前 200 条（加载窗 = 服务端排序窗 +
// WS 增量），落在窗外的 WS 新行不会挤掉当前前 200。
/** 委托列 key → 服务端 `sort` 白名单字段（契约 rest §2.9.2「行排序」委托白名单） */
const ORDER_SORT_FIELDS: Readonly<Record<string, string>> = {
  orderContract: 'instrument_id',
  source: 'strategy_id',
  account: 'account_id',
  direction: 'direction',
  // 「已成/总」列以已成数量 volume_traded 为排序键（服务端白名单列；总委托量不是单一主键）
  filled: 'volume_traded',
  price: 'price',
  avgPrice: 'avg_price',
  time: 'time',
  status: 'status',
}

/** 方向定义序（契约 rest §2.9.3：Long / Short / Net / Unknown） */
const ORDER_DIRECTION_SORT_ORDER: readonly string[] = ['Long', 'Short', 'Net', 'Unknown']
/** 委托状态定义序（契约 rest §2.9.3 列示顺序，Unknown 最后） */
const ORDER_STATUS_SORT_ORDER: readonly string[] = [
  'Submitting', 'NotTraded', 'PartTraded', 'AllTraded', 'Cancelled', 'Rejected',
  'PartTradedCancelled', 'Unknown',
]

/** 委托表可排序列：固定核心「合约」+ 8 可调数据列；「操作」列不在其中 */
const ORDER_SORTABLE_KEYS: readonly string[] = [
  ...ORDER_CORE_COLUMNS.map(column => column.key),
  ...ORDER_COLUMNS.map(column => column.key),
]

/**
 * 委托列排序值（口径与服务端 rest §2.9.2 同源）：
 * - 文本：合约 `instrument_id` / 策略 `strategy_id` / 账户 `account_id`（账户显示展示名，但排序键
 *   与服务端白名单同源——服务端无展示名，#1370 交易委托先例）；
 * - 枚举：买卖按 §2.9.3 方向列示顺序、状态按 §2.9.3 状态列示顺序（Unknown 最后）；
 * - 数字：已成取 `volume_traded`、价格取 `price`、均价取 `avg_price`；
 * - 均价：未成交（`volume_traded=0`）按空值（与服务端 `CASE WHEN volume_traded=0 THEN NULL` 同口径）；
 * - 时间：无日期列 → 只按交易日内秒（`(time+21600)%86400`，`time=-1` 按 -1），不按显示串；
 * - 未知 key 兜底空文本（不抛、不抖动）。
 */
function orderSortValue(row: TdOrderRow, key: string): TableRowSortValue {
  switch (key) {
    case 'orderContract':
      return textSortValue(row.instrument_id)
    case 'source':
      return textSortValue(row.strategy_id)
    case 'account':
      return textSortValue(row.account_id)
    case 'direction':
      return enumSortValue(row.direction, ORDER_DIRECTION_SORT_ORDER)
    case 'filled':
      return numberSortValue(row.volume_traded)
    case 'price':
      return numberSortValue(row.price)
    case 'avgPrice':
      return numberSortValue(row.volume_traded === 0 ? null : row.avg_price)
    case 'time':
      return timeSortValue(null, row.time)
    case 'status':
      return enumSortValue(row.status, ORDER_STATUS_SORT_ORDER)
    default:
      return textSortValue(null)
  }
}

const orderRowSort = useTableRowSort<TdOrderRow>({
  pageId: 'dashboard:orders',
  sortableKeys: ORDER_SORTABLE_KEYS,
  rows: () => ordersStore.rows,
  valueOf: orderSortValue,
  // 业务唯一键 = order_id（契约 rest §2.9.2：ORDER BY <sort> <dir>, order_id ASC）——数值键按数值比较
  tieBreakOf: row => row.order_id,
})

/** 委托表当前展示的前 200 条源行：未开启排序 = store 默认序前 200（既有行为不变）；排序时 = 当前排序序前 200 */
const orderDisplayRows = computed<readonly TdOrderRow[]>(
  () => orderRowSort.sortedRows.value.slice(0, 200),
)

/** 委托面板行视图模型（契约行 → 表格展示串；`orderRows` 为当前展示前 200 条的投影） */
const orderRows = computed<OrderPanelRow[]>(() => orderDisplayRows.value.map(projectOrderRow))

// 排序状态 → 服务端 sort/dir 查询参数（共享 `serverRowSortQuery`）：排序纳入查询作用域
// （rest §2.9.2），切换 / 取消排序必须从首页重拉（`setSortQuery` 默认清旧行、丢游标、带新参数，
// 取消时请求不带 sort/dir 回默认序）。初始恢复的持久化排序用 `reload:false` 只预置，首页请求
// 由 onMounted 的 `ordersStore.init()` 自动携带。共享 `watchRowSortChange`（非 immediate）。
void ordersStore.setSortQuery(serverRowSortQuery(orderRowSort.sort.value, ORDER_SORT_FIELDS), { reload: false })
watchRowSortChange(orderRowSort, () => {
  void ordersStore.setSortQuery(serverRowSortQuery(orderRowSort.sort.value, ORDER_SORT_FIELDS))
})

const orderColumnState = useTableColumnState<DashboardColumn, OrderPanelRow>({
  pageId: 'dashboard:orders',
  columns: orderColumns,
  fixedCoreColumns: ORDER_CORE_COLUMNS,
  adapter: createSyncedTableColumnStateAdapter(),
  loadedRows: orderRows,
  cellText: orderCellMeasureText,
})

const {
  orderedColumns: orderedOrderColumns,
  visibleColumns: visibleOrderColumns,
  visibleKeys: visibleOrderKeys,
  narrowHiddenKeys: narrowHiddenOrderKeys,
  columnWidthOf: orderColumnWidthOf,
  columnStyleOf: orderColumnStyleOf,
  cellStyle: orderCellStyle,
  hasWidthOverrides: orderHasWidthOverrides,
  startColumnResize: startOrderColumnResize,
  nudgeColumnWidth: nudgeOrderColumnWidth,
  resetColumnWidth: resetOrderColumnWidth,
  resetColumnWidths: resetOrderColumnWidths,
  disposeColumnWidths: disposeOrderColumnWidths,
  moveColumnUp: moveOrderColumnUp,
  moveColumnDown: moveOrderColumnDown,
  toggleColumnVisible: toggleOrderColumnVisible,
} = orderColumnState

const { columnSettingsOpen: orderColumnSettingsOpen, restoreColumnDefaults: restoreOrderColumnDefaults } =
  useTdColumnSettings(orderColumnState)

/**
 * 委托单元格 `title`：「账户」列恒为账户 ID（空不给 title，避免压掉行级 title）；
 * 「操作」列永不给 title（按钮自带 `title` / 可访问名）；其它列仅在文本被截断时给全文——
 * 未截断不给 td title，否则会压掉行级 `title`（双击或按 Enter 撤单）。截断判据用
 * {@link orderCellMeasureText}（含合约列图标占位），title 文本用 {@link orderCellText}
 * （数据全文，图标是装饰性字形不进 title）。
 */
function orderCellTitle(ord: OrderPanelRow, column: DashboardColumn): string | undefined {
  if (column.key === 'action') return undefined
  if (column.key === 'account') return ord.accountId || undefined
  if (!columnTextTruncated(orderCellMeasureText(ord, column), orderColumnWidthOf(column), { column })) return undefined
  return cellTitleText(orderCellText(ord, column))
}

/**
 * 空态行 colspan = 固定核心列（`ORDER_CORE_COLUMNS`，合约）+ 当前可见可调列（admin 默认
 * 1 + 8 + 1 = 10 / 非 admin 9）；可调列隐藏后递减，核心列不参与隐藏；保底 1。
 */
const orderEmptyColspan = computed(() => Math.max(
  1,
  ORDER_CORE_COLUMNS.length + visibleOrderColumns.value.length,
))

/**
 * 委托可调数据单元格类：列声明类 + 既有方向 / 均价的条件色类（不回归）。#1232：均价列去掉
 * `cell-inherit` 深色例外（只在占位「—」时弱化），其余数据格统一普通字重 / 同一文字色；
 * 可调列不再承接冻结（固定核心首列在模板里硬编码 `frozen`）。
 */
function orderCellClasses(
  ord: OrderPanelRow,
  column: DashboardColumn,
): (string | false | undefined)[] {
  return [
    column.className,
    column.key === 'direction' ? (tdDirectionColorClass(ord.direction) || 'cell-muted') : '',
    column.key === 'avgPrice' ? (ord.avgPrice === '—' ? 'cell-muted' : '') : '',
  ]
}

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
const orderNoOnlineBanner = tdPanelNoOnlineBannerText()

/** 空表槽位文案：只有「状态机确认 empty + 仅挂单过滤」时「无挂单」才是已知事实；
 *  降级/加载/失败/未知时必须先说状态（不得把「无法确认」说成「无挂单」）。 */
const orderEmptySlotText = computed<string>(() =>
  onlyPending.value && orderRows.value.length > 0 && orderPanelState.value === 'empty'
    ? '无挂单'
    : orderEmptyText.value,
)

// === 策略面板：真实数据（#1007，契约 rest §2.14 / §4）===
// 数据源 = useStrategiesStore()：REST 基线 + process_config / process_status 实时镜像合并。
// 只展示 enabled === true 的策略；面板只读（启停 / 移除仅在策略页）；双击或 Enter 打开
// 策略控制台入口（管理员写入口状态，非管理员给可见无权限提示）。
const visibleStrategies = computed<StrategyItem[]>(() =>
  strategiesStore.strategies.filter(item => item.enabled === true),
)

function strategyDisplay(item: StrategyItem) {
  return strategyStateDisplay(item.state, item.enabled, item.restart_pending)
}

function strategyTagClass(item: StrategyItem): string {
  return strategyStateTagClass(strategyDisplay(item).tone)
}

/** 非管理员激活策略行时的可见无权限提示（不得静默无反应 / 不得打开控制台） */
const strategyConsoleDeniedText = ref<string | null>(null)

function openStrategyEntry(id: string): void {
  if (isAdmin.value) {
    strategyConsoleDeniedText.value = null
    strategyConsole.openStrategyConsole(id)
    return
  }
  strategyConsoleDeniedText.value = '无权限打开策略控制台（仅管理员可用）'
}

// === 消息面板：真实通知（契约 notify-ui / rest §2.6，ADR 0060）===
// 数据源 = useNotifyStore()：REST 历史基线（App.vue 登录后拉一次）+ WS `notify_ui` 增量。
// 已是 dzweb 折叠后的结果（ADR 0060 决策 4），`count > 1` 时行尾显示 ×N。
const notifyStore = useNotifyStore()

/**
 * 相对时间（「3 分钟前」）——面板空间有限，绝对时间留给「查看全部」抽屉。
 * 取整与单位档只有 `formatAgeAgo` 一份（composables/format）；本视图只把毫秒时间戳
 * 换算成秒，不复制第二套「多久以前」口径（#539 M6）。
 */
function relativeTime(ts: number): string {
  return formatAgeAgo(Math.max(0, Math.floor((Date.now() - ts) / 1000)))
}

/**
 * 元信息行：「相对时间 · 账户 · 来源」（#845，父 spec #842「通知的账户身份」）。
 *
 * 段的取值与顺序只有 `notifyMetaText` 一份实现，与消息中心抽屉共用（两处只有时间口径不同）。
 * 账户展示名按 `account_id` 现查——`displayName` 是账户展示名的唯一入口，**不缓存名字副本**；
 * 镜像未加载时它回落 ID，这是可接受的降级（父 spec Further Notes）。
 *
 * 每行在渲染期算两次（正文 + `title`）是刻意取舍：`relativeTime` 读 `Date.now()`，**不得**
 * 把结果缓存进 `notifyRows` 的 computed——那样「N 分钟前」只会随通知列表变化刷新，7×24 面板
 * 上会停在旧值（其它面板的 WS 帧每秒都在触发重渲染，旧实现靠这一点保新鲜）。
 */
function notifyMsgMeta(msg: NotifyItem): string {
  return notifyMetaText({
    time: relativeTime(msg.timestamp),
    accountId: msg.account_id,
    accountName: msg.account_id ? tdAccountsStore.displayName(msg.account_id) : undefined,
    source: msg.source,
  })
}

const notifyRows = computed(() => notifyStore.recent)

/** 已展开明细的通知 id 集合（组件内内存，不持久化） */
const expandedNotifyIds = ref(new Set<string>())

function isNotifyExpanded(id: string): boolean {
  return expandedNotifyIds.value.has(id)
}

function toggleNotifyExpand(id: string): void {
  const next = new Set(expandedNotifyIds.value)
  if (next.has(id)) next.delete(id)
  else next.add(id)
  expandedNotifyIds.value = next
}

// === 面板聚合数：一律由行数据计算（issue #200）===
// 历史版本硬编码 2/3、7/8、2/12、5/5 与展示行互相矛盾；此处改为派生，
// 行数据变化时聚合数自动跟随，不可能再漂移。
const ordersAggregate = computed(
  () => `${orderRows.value.filter(o => o.icon === 'pending').length}/${orderRows.value.length} 笔`,
)
const strategyAggregate = computed(() => {
  const total = visibleStrategies.value.length
  const running = visibleStrategies.value.filter(s => s.state === 'Running').length
  return `${running}/${total}`
})
const strategyFooter = computed(() => {
  const total = visibleStrategies.value.length
  const running = visibleStrategies.value.filter(s => s.state === 'Running').length
  return `总计: ${total} 应运行, ${running} 运行中, ${total - running} 未运行`
})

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
// 仪表盘账户范围的账户名字仍只能从注册表取；契约 rest §2.9.9）。
onMounted(() => {
  void positionsStore.init()
  void fundsStore.init()
  void ordersStore.init()
  void tdAccountsStore.init()
  if (!strategiesStore.loaded) void strategiesStore.load()
})

onUnmounted(() => {
  onSplitterMouseUp()
  disposeFundColumnWidths()
  disposeOrderColumnWidths()
  disposePositionColumnWidths()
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
      <!-- Left Panel -->
      <div ref="leftPanelEl" class="dashboard-left-panel">

        <!-- Position Monitor（#249：真实持仓；契约 rest §2.9.4 / 契约 webui-ws §2.5/§5） -->
        <div class="dashboard-panel dashboard-panel--position" :style="{ '--dashboard-panel-flex': `${positionFlex} 1 0%` }">
          <div class="dashboard-panel__hd">
            <span class="dashboard-panel__title">
              <span class="dashboard-panel__title-text">持仓</span>
              <span
                class="dashboard-panel__note"
                data-test="position-strategy-note"
                :data-position-eval-state="positionEvalState"
              >{{ positionStrategyNote }}</span>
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
                <input v-model="hideMatchedPositions" type="checkbox" data-test="position-hide-matched">
                <span class="ds-check__box"></span> 隐藏匹配行
              </label>
              <!-- 聚合数颜色（#358 AC6）：`0/0` 不是「健康」的证明，成功色只在有持仓组时应用 -->
              <span
                data-test="position-aggregate"
                class="dashboard-panel__aggregate"
                :class="{ 'dashboard-panel__aggregate--positive': positionRows.length > 0 }"
                title="净仓非零行/全部行"
              >{{ positionAggregate }}</span>
              <!-- 列设置入口（#1177）：与资金 / 委托及交易数据表「列」入口同型（可访问名一致），
                   打开共享 TdColumnSettingsDialog；状态全在 positionColumnState。 -->
              <button
                class="ds-btn ds-btn--secondary ds-btn--sm dashboard-panel__column-settings"
                type="button"
                :aria-label="COLUMN_SETTINGS_ARIA_LABEL"
                data-test="dashboard-positions-open-column-settings"
                @click="positionColumnSettingsOpen = true"
              >列</button>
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
          <div v-if="positionsStore.truncated" class="dashboard-pos-truncated" role="status" data-test="position-truncated">
            持仓行数超过单次拉取上限，列表不完整；请用账户筛选缩小范围
          </div>
          <div v-if="positionsStore.error" class="dashboard-pos-error" role="alert">{{ positionsStore.error }}</div>
          <div class="auto-scroll">
            <!-- #1121：持仓表按内容定宽（`--content` 取消 min-width:100% 撑满；窄表右侧留空，
                 宽表在 .auto-scroll 内横滚且首列 sticky 保持；资金 / 委托表尺寸行为不变）。 -->
            <table class="ds-table ds-table--dense dashboard-panel__table dashboard-panel__table--content">
              <thead class="dashboard-panel__thead">
                <tr>
                  <!-- #1231：固定核心 4 列仍硬编码在前；前两列同时冻结（首列 left 0px，
                       差值列 left = 首列当前引擎宽，均经 `--frozen-column-offset` 传入），
                       4 列都挂共享列宽手柄锚点 `dashboard-panel__th` 并纳入列宽引擎。 -->
                  <th
                    class="frozen dashboard-panel__th"
                    :style="positionCoreColumnStyle(POSITION_INSTRUMENT_COLUMN)"
                    :title="POSITION_INSTRUMENT_COLUMN.label"
                    data-test="dashboard-positions-head-instrument"
                    :aria-sort="positionRowSort.ariaSortOf('instrument')"
                  >
                    <SortableColumnHeader
                      :label="POSITION_INSTRUMENT_COLUMN.label"
                      :direction="positionRowSort.directionOf('instrument')"
                      test-id="dashboard-positions-sort-instrument"
                      @sort="positionRowSort.toggleSort('instrument')"
                    >
                      <TableTextCell :width="positionColumnWidthOf(POSITION_INSTRUMENT_COLUMN)">{{ POSITION_INSTRUMENT_COLUMN.label }}</TableTextCell>
                    </SortableColumnHeader>
                    <ColumnResizeHandle
                      :label="POSITION_INSTRUMENT_COLUMN.label"
                      :width="positionColumnWidthOf(POSITION_INSTRUMENT_COLUMN)"
                      :min="COLUMN_WIDTH_OVERRIDE_MIN"
                      :max="COLUMN_WIDTH_OVERRIDE_MAX"
                      test-id="dashboard-positions-resize-instrument"
                      @start="startPositionColumnResize($event, POSITION_INSTRUMENT_COLUMN)"
                      @nudge="nudgePositionColumnWidth($event, POSITION_INSTRUMENT_COLUMN)"
                      @reset="resetPositionColumnWidth(POSITION_INSTRUMENT_COLUMN)"
                    />
                  </th>
                  <th
                    class="frozen frozen-last dashboard-panel__th"
                    :style="positionCoreColumnStyle(POSITION_DIFF_COLUMN)"
                    :title="POSITION_DIFF_COLUMN.label"
                    data-test="dashboard-positions-head-diff"
                    :aria-sort="positionRowSort.ariaSortOf('diff')"
                  >
                    <SortableColumnHeader
                      :label="POSITION_DIFF_COLUMN.label"
                      :direction="positionRowSort.directionOf('diff')"
                      test-id="dashboard-positions-sort-diff"
                      @sort="positionRowSort.toggleSort('diff')"
                    >
                      <TableTextCell :width="positionColumnWidthOf(POSITION_DIFF_COLUMN)">{{ POSITION_DIFF_COLUMN.label }}</TableTextCell>
                    </SortableColumnHeader>
                    <ColumnResizeHandle
                      :label="POSITION_DIFF_COLUMN.label"
                      :width="positionColumnWidthOf(POSITION_DIFF_COLUMN)"
                      :min="COLUMN_WIDTH_OVERRIDE_MIN"
                      :max="COLUMN_WIDTH_OVERRIDE_MAX"
                      test-id="dashboard-positions-resize-diff"
                      @start="startPositionColumnResize($event, POSITION_DIFF_COLUMN)"
                      @nudge="nudgePositionColumnWidth($event, POSITION_DIFF_COLUMN)"
                      @reset="resetPositionColumnWidth(POSITION_DIFF_COLUMN)"
                    />
                  </th>
                  <th
                    class="dashboard-panel__th"
                    :style="positionCoreColumnStyle(POSITION_ACCOUNT_NET_COLUMN)"
                    :title="POSITION_ACCOUNT_NET_COLUMN.label"
                    data-test="dashboard-positions-head-accountNet"
                    :aria-sort="positionRowSort.ariaSortOf('accountNet')"
                  >
                    <SortableColumnHeader
                      :label="POSITION_ACCOUNT_NET_COLUMN.label"
                      :direction="positionRowSort.directionOf('accountNet')"
                      test-id="dashboard-positions-sort-accountNet"
                      @sort="positionRowSort.toggleSort('accountNet')"
                    >
                      <TableTextCell :width="positionColumnWidthOf(POSITION_ACCOUNT_NET_COLUMN)">{{ POSITION_ACCOUNT_NET_COLUMN.label }}</TableTextCell>
                    </SortableColumnHeader>
                    <ColumnResizeHandle
                      :label="POSITION_ACCOUNT_NET_COLUMN.label"
                      :width="positionColumnWidthOf(POSITION_ACCOUNT_NET_COLUMN)"
                      :min="COLUMN_WIDTH_OVERRIDE_MIN"
                      :max="COLUMN_WIDTH_OVERRIDE_MAX"
                      test-id="dashboard-positions-resize-accountNet"
                      @start="startPositionColumnResize($event, POSITION_ACCOUNT_NET_COLUMN)"
                      @nudge="nudgePositionColumnWidth($event, POSITION_ACCOUNT_NET_COLUMN)"
                      @reset="resetPositionColumnWidth(POSITION_ACCOUNT_NET_COLUMN)"
                    />
                  </th>
                  <th
                    class="dashboard-panel__th"
                    :style="positionCoreColumnStyle(POSITION_STRATEGY_NET_COLUMN)"
                    :title="POSITION_STRATEGY_NET_COLUMN.label"
                    data-test="dashboard-positions-head-strategyNet"
                    :aria-sort="positionRowSort.ariaSortOf('strategyNet')"
                  >
                    <SortableColumnHeader
                      :label="POSITION_STRATEGY_NET_COLUMN.label"
                      :direction="positionRowSort.directionOf('strategyNet')"
                      test-id="dashboard-positions-sort-strategyNet"
                      @sort="positionRowSort.toggleSort('strategyNet')"
                    >
                      <TableTextCell :width="positionColumnWidthOf(POSITION_STRATEGY_NET_COLUMN)">{{ POSITION_STRATEGY_NET_COLUMN.label }}</TableTextCell>
                    </SortableColumnHeader>
                    <ColumnResizeHandle
                      :label="POSITION_STRATEGY_NET_COLUMN.label"
                      :width="positionColumnWidthOf(POSITION_STRATEGY_NET_COLUMN)"
                      :min="COLUMN_WIDTH_OVERRIDE_MIN"
                      :max="COLUMN_WIDTH_OVERRIDE_MAX"
                      test-id="dashboard-positions-resize-strategyNet"
                      @start="startPositionColumnResize($event, POSITION_STRATEGY_NET_COLUMN)"
                      @nudge="nudgePositionColumnWidth($event, POSITION_STRATEGY_NET_COLUMN)"
                      @reset="resetPositionColumnWidth(POSITION_STRATEGY_NET_COLUMN)"
                    />
                  </th>
                  <th
                    v-for="column in visiblePositionColumns"
                    :key="column.key"
                    :class="positionHeadClasses(column)"
                    :style="positionColumnStyleOf(column)"
                    :data-test="`dashboard-positions-head-${column.key}`"
                    :title="column.label"
                    :aria-sort="positionRowSort.ariaSortOf(column.key)"
                  >
                    <SortableColumnHeader
                      :label="column.label"
                      :direction="positionRowSort.directionOf(column.key)"
                      :test-id="`dashboard-positions-sort-${column.key}`"
                      @sort="positionRowSort.toggleSort(column.key)"
                    >
                      <TableTextCell :width="positionColumnWidthOf(column)">{{ column.label }}</TableTextCell>
                    </SortableColumnHeader>
                    <ColumnResizeHandle
                      :label="column.label"
                      :width="positionColumnWidthOf(column)"
                      :min="COLUMN_WIDTH_OVERRIDE_MIN"
                      :max="COLUMN_WIDTH_OVERRIDE_MAX"
                      :test-id="`dashboard-positions-resize-${column.key}`"
                      @start="startPositionColumnResize($event, column)"
                      @nudge="nudgePositionColumnWidth($event, column)"
                      @reset="resetPositionColumnWidth(column)"
                    />
                  </th>
                  <!-- 行内「下单」入口：双击不可键盘化（#549 user story 18），除 tabindex+Enter 外
                       另给一个可被发现的按钮路径（票面「行内另有可发现的『下单』入口」）。
                       #1076：整列（表头 + 数据单元格）加 `dashboard-panel__op-col` 钩子——精细指针
                       桌面由 CSS 隐藏，触摸主指针显示。 -->
                  <th v-if="isAdmin" class="dashboard-panel__op-col">操作</th>
                </tr>
              </thead>
              <tbody>
                <!-- 双击 / 选中后 Enter = 快速平仓预填（#554）。行本身不是控件，双击是便捷路径；
                     键盘等效由 tabindex + Enter 提供，另有无障碍按钮（行内「下单」）。 -->
                <!-- eslint-disable-next-line vuejs-accessibility/no-static-element-interactions -- 行不是控件：双击是便捷路径，键盘等效路径由 tabindex=0 + Enter 与行内「下单」按钮共同提供（#549 user story 18） -->
                <tr
                  v-for="row in sortedVisiblePositionRows"
                  :key="row.key"
                  :class="{ 'dashboard-row--offline': !isAccountReady(row.account_id, positionsStore.onlineAccounts) }"
                  :data-account-id="row.account_id"
                  :data-position-kind="row.kind"
                  :tabindex="isAdmin && row.kind === 'actual' ? 0 : undefined"
                  :title="isAdmin && row.kind === 'actual' ? '双击或按 Enter 打开下单板（预填平仓单）' : undefined"
                  data-test="position-row"
                  @dblclick="openPositionOrderTicket(row)"
                  @keydown.enter.self="openPositionOrderTicket(row)"
                >
                  <td
                    class="frozen cell-text dashboard-panel__cell-strong"
                    :style="positionCoreColumnStyle(POSITION_INSTRUMENT_COLUMN)"
                    :title="positionCoreCellTitle(row, POSITION_INSTRUMENT_COLUMN)"
                    data-test="position-row-instrument"
                  >
                    <TableTextCell :width="positionColumnWidthOf(POSITION_INSTRUMENT_COLUMN)">{{ row.instrument_id }}</TableTextCell>
                  </td>
                  <!-- #1128：策略净仓 / 持仓差值来自 system_alerts.positions（契约 webui-ws §2.6 /
                       §5 第 25 条）；不可判定显示 —（不拿 0 冒充），非 0 差值带涨跌色与预警图标。
                       #1231 曾把预警图标改为内置纯叉号 Close（不用文本 ×）；#1305 改为内置
                       warning-fill 实心警示三角（12px、位于差值左侧）；差值列 title 保持
                       `row.diffTitle` 一字不变。 -->
                  <td
                    class="frozen frozen-last cell-num"
                    :class="row.diffClass"
                    :style="positionCoreColumnStyle(POSITION_DIFF_COLUMN)"
                    :title="row.diffTitle"
                    data-test="position-row-diff"
                  >
                    <TableTextCell :width="positionColumnWidthOf(POSITION_DIFF_COLUMN)"><span
                      v-if="row.diffWarning"
                      class="position-diff-warning-icon"
                      data-test="position-row-diff-warning"
                    ><Icon name="warning-fill" :size="12" /></span>{{ row.diffText }}</TableTextCell>
                  </td>
                  <td
                    class="cell-num"
                    :class="row.accountNetClass"
                    :style="positionCoreColumnStyle(POSITION_ACCOUNT_NET_COLUMN)"
                    :title="positionCoreCellTitle(row, POSITION_ACCOUNT_NET_COLUMN)"
                    data-test="position-row-net"
                  >
                    <TableTextCell :width="positionColumnWidthOf(POSITION_ACCOUNT_NET_COLUMN)">{{ row.accountNetText }}</TableTextCell>
                  </td>
                  <td
                    class="cell-num"
                    :class="row.strategyNetClass"
                    :style="positionCoreColumnStyle(POSITION_STRATEGY_NET_COLUMN)"
                    :title="positionCoreCellTitle(row, POSITION_STRATEGY_NET_COLUMN)"
                    data-test="position-row-strategy-net"
                  >
                    <TableTextCell :width="positionColumnWidthOf(POSITION_STRATEGY_NET_COLUMN)">{{ row.strategyNetText }}</TableTextCell>
                  </td>
                  <td
                    v-for="column in visiblePositionColumns"
                    :key="column.key"
                    :class="positionCellClasses(row, column)"
                    :style="positionCellStyle(column.key)"
                    :data-test="`dashboard-positions-cell-${column.key}`"
                    :title="positionCellTitle(row, column)"
                  >
                    <TableTextCell :width="positionColumnWidthOf(column)">{{ positionCellText(row, column) }}</TableTextCell>
                  </td>
                  <td v-if="isAdmin" class="cell-center dashboard-panel__op-col">
                    <button
                      v-if="row.kind === 'actual' && row.group"
                      type="button"
                      class="ds-btn ds-btn--ghost ds-btn--sm"
                      data-test="position-order-entry"
                      :aria-label="`对 ${row.instrument_id} 下单（预填平仓单）`"
                      title="打开下单板（预填平仓单）"
                      @click="openPositionOrderTicket(row)"
                    >下单</button>
                    <span v-else class="cell-muted">—</span>
                  </td>
                </tr>
                <!-- 空态：状态互斥（#358）——降级 / 加载中 / 加载失败 / 持仓未知 / 暂无持仓。
                     原先 `v-if="!loading"` 把「加载中」分支变成死代码（tbody 空白），
                     且 error 态因 initialized 在 finally 里置 true 而落到「暂无持仓」——
                     两处都是把「无法确认」说成「没有」。状态判定统一由 tdPanelState 给出。
                     #792 起本面板不再进入「无在线账户」态（离线账户有快照就照常显示行，
                     没有快照则是「暂无持仓」），该态只服务委托面板。 -->
                <tr v-if="visiblePositionRows.length === 0">
                  <td :colspan="positionColumnCount" class="dashboard-pos-empty" data-test="position-empty">{{ positionEmptyText }}</td>
                </tr>
              </tbody>
            </table>
          </div>
          <!-- 列设置（#1177）：与交易数据页 / 资金 / 委托表共用同一个面板组件与「恢复默认」toast 撤销胶水；
               可调列只有账户 + 12 个多空持仓列，固定核心列与操作列不在对话框里。 -->
          <TdColumnSettingsDialog
            :open="positionColumnSettingsOpen"
            :columns="orderedPositionColumns"
            :visible-keys="visiblePositionKeys"
            :narrow-hidden-keys="narrowHiddenPositionKeys"
            :has-width-overrides="positionHasWidthOverrides"
            :intro="DASHBOARD_COLUMN_SETTINGS_INTRO"
            @close="positionColumnSettingsOpen = false"
            @toggle-visible="togglePositionColumnVisible"
            @move-up="movePositionColumnUp"
            @move-down="movePositionColumnDown"
            @reset-widths="resetPositionColumnWidths"
            @restore-defaults="restorePositionColumnDefaults"
          />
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
              </span>
              <div class="dashboard-panel__tools">
                <span data-test="fund-aggregate" class="dashboard-panel__aggregate" title="在线账户/全部账户">{{ fundAggregate }}</span>
                <!-- 资金标题行批量刷新（#1121；契约 rest §2.9.11 / 契约 webui-ws §5 第 15 条）：
                     对在线（Ready）账户逐个调单账户刷新端点（不调 refresh_all）；离线跳过，
                     任一账户 pending 时禁用并显示等待态（data-pending 驱动图标旋转）。 -->
                <button
                  class="ds-btn ds-btn--ghost ds-btn--sm dashboard-fund-refresh-all"
                  type="button"
                  data-test="fund-refresh-all"
                  :data-pending="fundRefreshPending ? 'true' : undefined"
                  :disabled="fundRefreshableAccounts.length === 0 || fundRefreshPending"
                  :title="fundRefreshAllTitle"
                  @click="onRefreshAllFunds"
                >
                  <Icon name="Refresh" :size="14" />
                  刷新全部在线账户
                </button>
                <!-- 列设置入口（#1122）：与交易数据表「列」入口同型（可访问名一致），
                     打开共享 TdColumnSettingsDialog；状态全在 fundColumnState。 -->
                <button
                  class="ds-btn ds-btn--secondary ds-btn--sm dashboard-panel__column-settings"
                  type="button"
                  :aria-label="COLUMN_SETTINGS_ARIA_LABEL"
                  data-test="dashboard-funds-open-column-settings"
                  @click="fundColumnSettingsOpen = true"
                >列</button>
              </div>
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
            <div class="auto-scroll">
              <!-- #1122：可调表头与数据单元格都由 FUND_COLUMNS 驱动（顺序 / 显隐 / 列宽同源）。
                   #1232：固定核心首列「账户」硬编码在可调列之前（不进对话框、不可隐藏 / 调整列顺序、
                   始终冻结，挂列宽手柄锚点并纳入共享列宽引擎）；隐藏可调列不渲染。 -->
              <table class="ds-table ds-table--normal dashboard-panel__table">
                <thead class="dashboard-panel__thead">
                  <tr>
                    <th
                      class="frozen dashboard-panel__th"
                      :style="fundColumnStyleOf(FUND_CORE_COLUMN)"
                      :title="FUND_CORE_COLUMN.label"
                      data-test="dashboard-funds-head-fundAccount"
                      :aria-sort="fundRowSort.ariaSortOf('fundAccount')"
                    >
                      <SortableColumnHeader
                        :label="FUND_CORE_COLUMN.label"
                        :direction="fundRowSort.directionOf('fundAccount')"
                        test-id="dashboard-funds-sort-fundAccount"
                        @sort="fundRowSort.toggleSort('fundAccount')"
                      >
                        <TableTextCell :width="fundColumnWidthOf(FUND_CORE_COLUMN)">{{ FUND_CORE_COLUMN.label }}</TableTextCell>
                      </SortableColumnHeader>
                      <ColumnResizeHandle
                        :label="FUND_CORE_COLUMN.label"
                        :width="fundColumnWidthOf(FUND_CORE_COLUMN)"
                        :min="COLUMN_WIDTH_OVERRIDE_MIN"
                        :max="COLUMN_WIDTH_OVERRIDE_MAX"
                        test-id="dashboard-funds-resize-fundAccount"
                        @start="startFundColumnResize($event, FUND_CORE_COLUMN)"
                        @nudge="nudgeFundColumnWidth($event, FUND_CORE_COLUMN)"
                        @reset="resetFundColumnWidth(FUND_CORE_COLUMN)"
                      />
                    </th>
                    <th
                      v-for="column in visibleFundColumns"
                      :key="column.key"
                      :class="columnHeadClasses(column)"
                      :style="fundColumnStyleOf(column)"
                      :data-test="`dashboard-funds-head-${column.key}`"
                      :title="column.label"
                      :aria-sort="fundRowSort.ariaSortOf(column.key)"
                    >
                      <SortableColumnHeader
                        :label="column.label"
                        :direction="fundRowSort.directionOf(column.key)"
                        :test-id="`dashboard-funds-sort-${column.key}`"
                        @sort="fundRowSort.toggleSort(column.key)"
                      >
                        <TableTextCell :width="fundColumnWidthOf(column)">{{ column.label }}</TableTextCell>
                      </SortableColumnHeader>
                      <ColumnResizeHandle
                        :label="column.label"
                        :width="fundColumnWidthOf(column)"
                        :min="COLUMN_WIDTH_OVERRIDE_MIN"
                        :max="COLUMN_WIDTH_OVERRIDE_MAX"
                        :test-id="`dashboard-funds-resize-${column.key}`"
                        @start="startFundColumnResize($event, column)"
                        @nudge="nudgeFundColumnWidth($event, column)"
                        @reset="resetFundColumnWidth(column)"
                      />
                    </th>
                  </tr>
                </thead>
                <tbody>
                  <!-- 仪表盘账户范围内每账户一行（含未登录 / 网关未运行账户与 has_data:false
                       占位行）；无记录行的金额显示占位、title 说明原因——不用 0 冒充「无资金
                       记录」（契约 webui-ws §5 第 13 条）。#792：离线行只弱化样式，不加状态标记。 -->
                  <tr
                    v-for="row in sortedFundRows"
                    :key="row.account_id"
                    :class="{ 'dashboard-row--offline': !row.ready }"
                    data-test="fund-row"
                    :data-account-id="row.account_id"
                    :title="row.has_data ? undefined : '该账户无资金记录'"
                  >
                    <td
                      class="frozen cell-text dashboard-panel__cell-strong"
                      :style="fundCellStyle(FUND_CORE_COLUMN.key)"
                      :title="fundCellTitle(row, FUND_CORE_COLUMN)"
                      data-test="dashboard-funds-cell-fundAccount"
                    >
                      <TableTextCell :width="fundColumnWidthOf(FUND_CORE_COLUMN)">{{ tdAccountsStore.displayName(row.account_id) }}</TableTextCell>
                    </td>
                    <td
                      v-for="column in visibleFundColumns"
                      :key="column.key"
                      :class="column.className"
                      :style="fundCellStyle(column.key)"
                      :data-test="`dashboard-funds-cell-${column.key}`"
                      :title="fundCellTitle(row, column)"
                    >
                      <TableTextCell :width="fundColumnWidthOf(column)">
                        <!-- 状态列 = 登录态（#509）：与交易账户页同一 StatusIndicator；
                             「在线/离线」不再作为界面词出现（它是登录态的另一种说法） -->
                        <template v-if="column.key === 'status'">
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
                        </template>
                        <template v-else-if="column.key === 'balance'">{{ formatTdMoney(row.balance) }}</template>
                        <template v-else-if="column.key === 'available'">{{ formatTdMoney(row.available) }}</template>
                        <template v-else-if="column.key === 'frozen'">{{ formatTdMoney(row.frozen) }}</template>
                        <template v-else-if="column.key === 'margin'">{{ formatTdMoney(row.margin) }}</template>
                        <template v-else-if="column.key === 'commission'">{{ formatTdMoney(row.commission) }}</template>
                        <template v-else-if="column.key === 'withdraw'">{{ formatTdMoney(row.withdraw_quota) }}</template>
                        <template v-else-if="column.key === 'flow'">{{ formatDepositWithdraw(row.deposit, row.withdraw) }}</template>
                      </TableTextCell>
                    </td>
                  </tr>
                  <!-- 空态：状态互斥（#358）——降级 / 加载中 / 加载失败 / 资金未知 / 暂无资金数据。
                       原先分两条规则（`!loading` 一条 + 兜底一条），语义正确但文案来源两处；
                       统一由 tdPanelState 给出，与持仓面板同一判定逻辑（契约 webui-ws §5 第 13 条）。
                       #792 删除了「数据日期」列（colspan 11 → 10）；#1121 删除「操作」列与
                       逐行刷新入口（colspan 10 → 9，刷新入口移到标题行「刷新全部在线账户」），
                       且本面板不再进入「无在线账户」态（离线账户有快照就照常显示行）。
                       #1122：colspan 跟随当前可见列数；#1232：固定核心首列（账户）恒参与计算且
                       不可隐藏，可调列隐藏后递减（默认 1 + 8 = 9）。 -->
                  <tr v-if="fundsStore.rows.length === 0">
                    <td :colspan="fundEmptyColspan" class="dashboard-fund-empty" data-test="fund-empty">{{ fundEmptyText }}</td>
                  </tr>
                </tbody>
              </table>
            </div>
            <!-- 列设置（#1122）：与交易数据页共用同一个面板组件与「恢复默认」toast 撤销胶水 -->
            <TdColumnSettingsDialog
              :open="fundColumnSettingsOpen"
              :columns="orderedFundColumns"
              :visible-keys="visibleFundKeys"
              :narrow-hidden-keys="narrowHiddenFundKeys"
              :has-width-overrides="fundHasWidthOverrides"
              :intro="DASHBOARD_COLUMN_SETTINGS_INTRO"
              @close="fundColumnSettingsOpen = false"
              @toggle-visible="toggleFundColumnVisible"
              @move-up="moveFundColumnUp"
              @move-down="moveFundColumnDown"
              @reset-widths="resetFundColumnWidths"
              @restore-defaults="restoreFundColumnDefaults"
            />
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
                <!-- 列设置入口（#1122）：与交易数据表「列」入口同型（可访问名一致），
                     打开共享 TdColumnSettingsDialog；状态全在 orderColumnState。 -->
                <button
                  class="ds-btn ds-btn--secondary ds-btn--sm dashboard-panel__column-settings"
                  type="button"
                  :aria-label="COLUMN_SETTINGS_ARIA_LABEL"
                  data-test="dashboard-orders-open-column-settings"
                  @click="orderColumnSettingsOpen = true"
                >列</button>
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
              <!-- #1122：可调表头与数据单元格都由 ORDER_COLUMNS（+ admin 时的操作列）驱动，
                   顺序 / 显隐 / 列宽同源；隐藏列不渲染。
                   #1232：固定核心首列「合约」硬编码在可调列之前（不进对话框、不可隐藏 / 调整列顺序、
                   始终冻结，挂列宽手柄锚点并纳入共享列宽引擎）；状态图标仍留在合约格内。
                   行内「撤单」入口（仅 admin，且仅非终态行）：
                   双击不可键盘化，因此除 tabindex+Enter 外另给一个可被发现的操作列。终态行的这一格
                   留空（#788）；#1076 整列加 `dashboard-panel__op-col` 钩子，精细指针桌面隐藏、
                   触摸主指针显示。 -->
              <table class="ds-table ds-table--dense dashboard-panel__table--stretch">
                <thead class="dashboard-panel__thead">
                  <tr>
                    <th
                      class="frozen dashboard-panel__th"
                      :style="orderColumnStyleOf(ORDER_CORE_COLUMN)"
                      :title="ORDER_CORE_COLUMN.label"
                      data-test="dashboard-orders-head-orderContract"
                      :aria-sort="orderRowSort.ariaSortOf(ORDER_CORE_COLUMN.key)"
                    >
                      <SortableColumnHeader
                        :label="ORDER_CORE_COLUMN.label"
                        :direction="orderRowSort.directionOf(ORDER_CORE_COLUMN.key)"
                        test-id="dashboard-orders-sort-orderContract"
                        @sort="orderRowSort.toggleSort(ORDER_CORE_COLUMN.key)"
                      >
                        <TableTextCell :width="orderColumnWidthOf(ORDER_CORE_COLUMN)">{{ ORDER_CORE_COLUMN.label }}</TableTextCell>
                      </SortableColumnHeader>
                      <ColumnResizeHandle
                        :label="ORDER_CORE_COLUMN.label"
                        :width="orderColumnWidthOf(ORDER_CORE_COLUMN)"
                        :min="COLUMN_WIDTH_OVERRIDE_MIN"
                        :max="COLUMN_WIDTH_OVERRIDE_MAX"
                        test-id="dashboard-orders-resize-orderContract"
                        @start="startOrderColumnResize($event, ORDER_CORE_COLUMN)"
                        @nudge="nudgeOrderColumnWidth($event, ORDER_CORE_COLUMN)"
                        @reset="resetOrderColumnWidth(ORDER_CORE_COLUMN)"
                      />
                    </th>
                    <th
                      v-for="column in visibleOrderColumns"
                      :key="column.key"
                      :class="columnHeadClasses(column)"
                      :style="orderColumnStyleOf(column)"
                      :data-test="`dashboard-orders-head-${column.key}`"
                      :title="column.label"
                      :aria-sort="orderRowSort.ariaSortOf(column.key)"
                    >
                      <SortableColumnHeader
                        v-if="orderRowSort.isSortable(column.key)"
                        :label="column.label"
                        :direction="orderRowSort.directionOf(column.key)"
                        :test-id="`dashboard-orders-sort-${column.key}`"
                        @sort="orderRowSort.toggleSort(column.key)"
                      >
                        <TableTextCell :width="orderColumnWidthOf(column)">{{ column.label }}</TableTextCell>
                      </SortableColumnHeader>
                      <!-- 不可排序列（管理员「操作」列）：无排序入口、无 aria-sort（ariaSortOf 返回 undefined） -->
                      <TableTextCell v-else :width="orderColumnWidthOf(column)">{{ column.label }}</TableTextCell>
                      <ColumnResizeHandle
                        :label="column.label"
                        :width="orderColumnWidthOf(column)"
                        :min="COLUMN_WIDTH_OVERRIDE_MIN"
                        :max="COLUMN_WIDTH_OVERRIDE_MAX"
                        :test-id="`dashboard-orders-resize-${column.key}`"
                        @start="startOrderColumnResize($event, column)"
                        @nudge="nudgeOrderColumnWidth($event, column)"
                        @reset="resetOrderColumnWidth(column)"
                      />
                    </th>
                  </tr>
                </thead>
                <tbody>
                  <!-- 双击 = 撤单对话框（#556）。行不是控件，双击是便捷路径；键盘等效 =
                       tabindex + Enter，另由行内「撤单」按钮提供可发现入口。打开语义由
                       useOrderCancelDialog 唯一持有（本面板是当前唯一入口）。
                       #788：终态行（AllTraded / Cancelled / Rejected / PartTradedCancelled）不给任何
                       入口——不渲染按钮、不加 tabindex/title，双击与 Enter 也不打开窗口；Unknown 等
                       其余不可撤状态照常打开并说明原因。
                       #1077：Enter 用 `self.prevent`——Modal 打开后焦点陷阱把焦点移到关闭按钮，
                       不阻止同一次 Enter 的默认动作会被浏览器作用到新焦点按钮上（对话框闪开即关）。 -->
                  <!-- eslint-disable-next-line vuejs-accessibility/no-static-element-interactions -- 行不是控件：双击是便捷路径，键盘等效路径由 tabindex=0 + Enter 与行内「撤单」按钮共同提供（#549 user story 18） -->
                  <tr
                    v-for="ord in visibleOrderRows"
                    :key="ord.orderId"
                    :class="ord.rowClass"
                    :tabindex="canCancel && ord.openable ? 0 : undefined"
                    :title="canCancel && ord.openable ? '双击或按 Enter 撤单' : undefined"
                    data-test="dashboard-order-row"
                    :data-order-id="ord.orderId"
                    @dblclick="ord.openable && openCancelDialog(ord.orderId)"
                    @keydown.enter.self.prevent="ord.openable && openCancelDialog(ord.orderId)"
                  >
                    <td
                      class="frozen cell-text dashboard-panel__cell-strong"
                      :style="orderCellStyle(ORDER_CORE_COLUMN.key)"
                      :title="orderCellTitle(ord, ORDER_CORE_COLUMN)"
                      data-test="dashboard-orders-cell-orderContract"
                    >
                      <TableTextCell :width="orderColumnWidthOf(ORDER_CORE_COLUMN)">
                        <span class="order-status-icon" :class="`order-status-icon--${ord.icon}`">{{ orderStatusIconGlyph(ord.icon) }}</span> {{ ord.contract }}
                      </TableTextCell>
                    </td>
                    <td
                      v-for="column in visibleOrderColumns"
                      :key="column.key"
                      :class="orderCellClasses(ord, column)"
                      :style="orderCellStyle(column.key)"
                      :data-test="`dashboard-orders-cell-${column.key}`"
                      :title="orderCellTitle(ord, column)"
                    >
                      <TableTextCell :width="orderColumnWidthOf(column)">
                        <template v-if="column.key === 'source'">{{ ord.source }}</template>
                        <template v-else-if="column.key === 'account'">{{ ord.account }}</template>
                        <template v-else-if="column.key === 'direction'">{{ tdDirectionText(ord.direction) }}</template>
                        <template v-else-if="column.key === 'filled'">{{ ord.filled }}</template>
                        <template v-else-if="column.key === 'price'">{{ ord.price }}</template>
                        <template v-else-if="column.key === 'avgPrice'">{{ ord.avgPrice }}</template>
                        <template v-else-if="column.key === 'time'">{{ ord.time }}</template>
                        <template v-else-if="column.key === 'status'">
                          <span v-if="ord.tagClass" class="ds-tag dashboard-panel__tag" :class="ord.tagClass">{{ ord.tagText }}</span>
                          <span v-else class="ds-tag dashboard-panel__tag dashboard-panel__tag--muted">{{ ord.tagText }}</span>
                        </template>
                        <template v-else-if="column.key === 'action'">
                          <button
                            v-if="ord.openable"
                            type="button"
                            class="ds-btn ds-btn--ghost ds-btn--sm dashboard-order-cancel"
                            data-test="dashboard-order-cancel-entry"
                            :aria-label="`撤单 ${ord.contract}（委托号 ${ord.orderId}）`"
                            title="打开撤单对话框"
                            @click.stop="openCancelDialog(ord.orderId)"
                          >撤单</button>
                        </template>
                      </TableTextCell>
                    </td>
                  </tr>
                  <!-- 空态：六态互斥（降级 / 加载中 / 加载失败 / 无在线账户 / 委托未知 / 暂无委托），
                       与持仓/资金面板同一判定逻辑；不显示假数据（#530 M2）。
                       #1122：colspan 跟随当前可见列数；#1232：固定核心首列（合约）恒参与计算且
                       不可隐藏，可调列隐藏后递减（admin 默认 1 + 8 + 1 = 10 / 非 admin 9）。 -->
                  <tr v-if="visibleOrderRows.length === 0">
                    <td :colspan="orderEmptyColspan" class="cell-muted cell-center" data-test="orders-empty">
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
            <!-- 列设置（#1122）：与交易数据页共用同一个面板组件与「恢复默认」toast 撤销胶水；
                 可用列集合随 canCancel 动态变化（操作列见 ORDER_ACTION_COLUMN） -->
            <TdColumnSettingsDialog
              :open="orderColumnSettingsOpen"
              :columns="orderedOrderColumns"
              :visible-keys="visibleOrderKeys"
              :narrow-hidden-keys="narrowHiddenOrderKeys"
              :has-width-overrides="orderHasWidthOverrides"
              :intro="DASHBOARD_COLUMN_SETTINGS_INTRO"
              @close="orderColumnSettingsOpen = false"
              @toggle-visible="toggleOrderColumnVisible"
              @move-up="moveOrderColumnUp"
              @move-down="moveOrderColumnDown"
              @reset-widths="resetOrderColumnWidths"
              @restore-defaults="restoreOrderColumnDefaults"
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

        <!-- Strategy List（#1007：真实数据，只展示 enabled=true；只读；双击/Enter 打开控制台入口） -->
        <div class="dashboard-panel dashboard-panel--strategy" :style="{ '--dashboard-panel-flex': `${strategyFlex} 1 0%` }">
          <div class="dashboard-panel__hd">
            <span class="dashboard-panel__title">
              <span class="dashboard-panel__title-text">策略</span>
            </span>
            <span data-test="strategy-aggregate" class="dashboard-panel__aggregate" title="运行中策略/应运行策略数">{{ strategyAggregate }}</span>
          </div>
          <div
            v-if="strategyConsoleDeniedText"
            class="dashboard-strategy-denied"
            role="alert"
            data-test="strategy-console-denied"
          >{{ strategyConsoleDeniedText }}</div>
          <div class="auto-scroll">
            <div
              v-if="strategiesStore.error"
              class="dashboard-pos-error"
              role="alert"
              data-test="strategy-error"
            >
              <span>{{ strategiesStore.error }}</span>
              <button
                type="button"
                class="ds-btn ds-btn--secondary ds-btn--sm"
                data-test="strategy-retry-btn"
                @click="strategiesStore.load()"
              >
                重试
              </button>
            </div>
            <div
              v-if="strategiesStore.loading && !strategiesStore.loaded"
              class="dashboard-panel__row"
              role="status"
              data-test="strategy-loading"
            >
              正在加载策略…
            </div>
            <!-- #1234：错误块不得压掉可渲染列表（镜像优先）；空态只在无错误且无可见策略时出现 -->
            <template
              v-if="visibleStrategies.length > 0 || (!strategiesStore.error && !(strategiesStore.loading && !strategiesStore.loaded))"
            >
              <!-- eslint-disable-next-line vuejs-accessibility/no-static-element-interactions -- 行不是控件：双击是便捷路径，键盘等效路径由 tabindex=0 + Enter 提供；非管理员激活给可见无权限提示 -->
              <div
                v-for="(strat, idx) in visibleStrategies"
                :key="strat.name"
                class="dashboard-panel__row"
                :class="{ 'dashboard-panel__row--divided-bottom': idx < visibleStrategies.length - 1 }"
                tabindex="0"
                :title="isAdmin ? '双击或按 Enter 打开策略控制台' : '双击或按 Enter；仅管理员可打开策略控制台'"
                data-test="strategy-row"
                :data-strategy-name="strat.name"
                @dblclick="openStrategyEntry(strat.name)"
                @keydown.enter.self="openStrategyEntry(strat.name)"
              >
                <div class="dashboard-panel__row-body">
                  <div class="dashboard-panel__row-title" data-test="strategy-row-title">{{ strat.name }}</div>
                  <div
                    v-if="strat.state === 'Crashed' && strat.message"
                    class="dashboard-panel__row-sub"
                    data-test="strategy-crash-message"
                  >{{ strat.message }}</div>
                </div>
                <span
                  class="ds-tag dashboard-panel__tag dashboard-panel__tag--fixed"
                  :class="strategyTagClass(strat)"
                  data-test="strategy-state"
                  :data-state-key="strategyDisplay(strat).key"
                >{{ strategyDisplay(strat).text }}</span>
              </div>
              <div
                v-if="visibleStrategies.length === 0 && !strategiesStore.error"
                class="dashboard-panel__row"
                data-test="strategy-empty"
              >
                <span class="dashboard-panel__tag--muted">暂无应运行策略</span>
              </div>
            </template>
            <div
              v-if="!strategiesStore.error && visibleStrategies.length > 0"
              class="dashboard-panel__footer"
              data-test="strategy-footer"
            >{{ strategyFooter }}</div>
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
                  {{ notifyDisplayMessage(msg) }}
                  <span v-if="msg.count > 1" class="dashboard-panel__msg-count">×{{ msg.count }}</span>
                </div>
                <div v-if="notifyCanExpand(msg)" class="dashboard-panel__msg-expand-row">
                  <button
                    type="button"
                    class="dashboard-panel__msg-expand-btn"
                    :aria-expanded="isNotifyExpanded(msg.id)"
                    data-test="dashboard-notify-expand"
                    @click="toggleNotifyExpand(msg.id)"
                  >{{ notifyExpandLabel(msg, isNotifyExpanded(msg.id)) }}</button>
                  <span
                    v-if="notifyRecentSummary(msg)"
                    class="dashboard-panel__msg-recent-summary"
                    data-test="dashboard-notify-recent-summary"
                  >{{ notifyRecentSummary(msg) }}</span>
                </div>
                <ul
                  v-if="isNotifyExpanded(msg.id)"
                  class="dashboard-panel__msg-recent"
                  data-test="dashboard-notify-recent"
                >
                  <li
                    v-for="(entry, i) in notifyRecentItems(msg)"
                    :key="`${msg.id}-${i}`"
                    class="dashboard-panel__msg-recent-item"
                    data-test="dashboard-notify-recent-item"
                  >
                    <span class="dashboard-panel__msg-recent-time">{{ relativeTime(entry.timestamp) }}</span>
                    <span class="dashboard-panel__msg-recent-msg">{{ entry.message }}</span>
                  </li>
                </ul>
                <!-- 元信息行单行不换行、超宽行末省略号（#845）：完整内容靠 title 悬停可读
                     （父 spec 用户故事 4「账户名很长时能通过悬停看到完整内容」） -->
                <div class="dashboard-panel__msg-meta" :title="notifyMsgMeta(msg)">{{ notifyMsgMeta(msg) }}</div>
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

/* 消息面板折叠近明细（#1312）：主展示为最新一条 + ×count，可展开查看最近 N 条 */
.dashboard-panel__msg-expand-row {
  display: flex;
  align-items: center;
  gap: var(--spacer-8);
  margin-top: var(--spacer-2);
  flex-wrap: wrap;
}

.dashboard-panel__msg-expand-btn {
  padding: 0;
  border: none;
  background: none;
  color: var(--status-primary-default);
  font-size: var(--font-size-10);
  cursor: pointer;
}

.dashboard-panel__msg-expand-btn:hover {
  text-decoration: underline;
}

.dashboard-panel__msg-recent-summary {
  color: var(--text-tertiary);
  font-size: var(--font-size-10);
}

.dashboard-panel__msg-recent {
  margin: var(--spacer-2) 0 0;
  padding: 0;
  list-style: none;
  display: flex;
  flex-direction: column;
  gap: var(--spacer-2);
}

.dashboard-panel__msg-recent-item {
  display: flex;
  align-items: baseline;
  gap: var(--spacer-8);
  color: var(--text-secondary);
  font-size: var(--font-size-10);
  line-height: var(--body-sm-line-height);
}

.dashboard-panel__msg-recent-time {
  flex-shrink: 0;
  color: var(--text-tertiary);
  font-variant-numeric: tabular-nums;
}

.dashboard-panel__msg-recent-msg {
  word-break: break-word;
}
</style>
