/**
 * 仪表盘持仓表行集合纯函数（#1128；契约 webui-ws §2.6 / §5 第 25 条）。
 *
 * 行集合 = 现有实际持仓分组（`stores/tdPositions` 的 `groups`）与 `system_alerts.positions`
 * 的并集，按 `(account_id, instrument_id)` 字符串升序稳定排序。`positions` 中缺少对应实际
 * 持仓分组的条目生成合成行（`kind='synthetic'`；后端已按「任一策略在该键非零」的纳入条件
 * 过滤，多策略净 0 但任一策略非零的键同样出现在 `positions` 中并按合成行纳入）。
 * 「策略净仓」「持仓差值」的唯一数据来源是 `system_alerts.positions`，前端只渲染、不重算：
 * `positions_ready=false`、未评估、条目缺失或 `status='unknown'` 时两列显示 `—`
 * （不显示 0、不宣称匹配）。
 *
 * 实际持仓分组的账户净仓 / 详情文本完全沿用既有口径（`group.netVolume`、
 * `hasUnknownDirection` → 「未知」、`positionDetailTexts`）；合成行的账户净仓取评估
 * `actual_net`，不可判定显示 `—`（不以 0 冒充）。
 */
import { TD_UNAVAILABLE_TEXT } from './tdOrderView'
import {
  TD_POSITION_DETAIL_COLUMNS,
  formatSignedVolume,
  positionDetailTexts,
  type TdPositionGroup,
} from './tdPositionView'
import type { SystemAlertsPayload, SystemAlertsPosition } from '@/types/generated'

export type PositionRowKind = 'actual' | 'synthetic'
export type PositionDiffState = 'unknown' | 'matched' | 'mismatch' | 'unknown-direction'

export interface DashboardPositionRow {
  /** `${account_id}|${instrument_id}` */
  key: string
  kind: PositionRowKind
  account_id: string
  instrument_id: string
  /** actual 行 = 实际分组；synthetic 行 = null */
  group: TdPositionGroup | null
  /** 命中的评估条目（未就绪 / 未评 / 缺失 = null） */
  entry: SystemAlertsPosition | null
  /** 数值（formatSignedVolume）或 '—' */
  strategyNetText: string
  /** '' 或 'cell-muted' */
  strategyNetClass: string
  strategyNetTitle: string
  /** 数值（formatSignedVolume）或 '—' */
  diffText: string
  /** '' | 'cell-muted' | 'diff-pos' | 'diff-neg' | 'position-diff-warning' */
  diffClass: string
  /** true → 渲染预警图标 */
  diffWarning: boolean
  diffTitle: string
  diffState: PositionDiffState
  /** actual 行 = group.netVolume；synthetic = 评估 actual_net（不可判定 null） */
  accountNetValue: number | null
  /** actual 行沿既有账户净仓展示口径（带符号 / 未知方向「未知」）；synthetic 取 formatSignedVolume(actual_net) 或 '—' */
  accountNetText: string
  /** actual 行沿既有账户净仓着色口径（红涨绿跌 / 未知方向中性）；synthetic 不可判定 'cell-muted'，否则 '' */
  accountNetClass: string
  /** actual 行沿既有未知方向 tooltip（其余为空）；synthetic 不可判定给说明 */
  accountNetTitle: string
  /** actual 行 = positionDetailTexts(group)；synthetic = TD_POSITION_DETAIL_COLUMNS 长度的 '—' */
  detailTexts: string[]
}

const TITLE_PENDING = '策略持仓评估结果尚未到达，无法判定是否匹配'
const TITLE_NOT_READY = '持仓评估数据未就绪，无法判定是否匹配'
const TITLE_MISSING = '评估结果中尚未包含该合约，无法判定是否匹配'
const TITLE_ENTRY_UNKNOWN = '该合约尚未获得账户持仓快照，无法判定是否匹配'
const TITLE_UNKNOWN_DIRECTION = '该合约存在未知方向（Unknown）的持仓，按不匹配警示；无法计算持仓差值'
const TITLE_DIFF_NULL = '账户实际净仓不可判定，无法计算持仓差值'
const TITLE_MATCHED = '策略净仓与账户净仓匹配（持仓差值 0）'
const TITLE_STRATEGY = '策略净仓（所有策略上报净手数之和，多正空负）'
const TITLE_SYNTHETIC_NET_UNKNOWN = '账户实际净仓不可判定，不以 0 冒充'
const TITLE_ACTUAL_NET_UNKNOWN = '该合约存在网关没读懂方向的持仓行，净仓无法计入（已标记为「未知」，不是 0）'

/** 净仓单元格类名（红涨绿跌，复用 dashboard.css 既有口径） */
function netVolumeClass(volume: number): string {
  return volume > 0 ? 'diff-pos' : volume < 0 ? 'diff-neg' : ''
}

function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === 'object' && value !== null && !Array.isArray(value)
}

function isFiniteNumber(value: unknown): value is number {
  return typeof value === 'number' && Number.isFinite(value)
}

function isNullableFiniteNumber(value: unknown): value is number | null {
  return value === null || isFiniteNumber(value)
}

/** 评估条目的防御式形状校验（非法条目跳过，不 throw） */
function isValidPositionEntry(value: unknown): value is SystemAlertsPosition {
  if (!isRecord(value)) return false
  if (typeof value.account_id !== 'string' || value.account_id.length === 0) return false
  if (typeof value.instrument_id !== 'string' || value.instrument_id.length === 0) return false
  if (!isNullableFiniteNumber(value.actual_net)) return false
  if (!isFiniteNumber(value.strategy_net)) return false
  if (!isNullableFiniteNumber(value.position_diff)) return false
  if (value.status !== 'matched' && value.status !== 'mismatched' && value.status !== 'unknown') return false
  if (value.unknown_direction !== undefined && typeof value.unknown_direction !== 'boolean') return false
  return true
}

export type SystemAlertsEvalState = 'pending' | 'not-ready' | 'ready'

/**
 * 评估载荷状态（#1128）：`null` = 尚未到达；`positions_ready !== true`（含非法形状）= 未就绪；
 * 仅 `positions_ready === true` = 就绪。面板附注 / `data-position-eval-state` 与行内 `—` 判定
 * 共用这一处状态树（避免两处各自重推后漂移）。
 */
export function systemAlertsEvalState(payload: SystemAlertsPayload | null): SystemAlertsEvalState {
  const raw: unknown = payload
  if (raw === null || raw === undefined) return 'pending'
  if (!isRecord(raw) || raw.positions_ready !== true) return 'not-ready'
  return 'ready'
}

interface AlertsRead {
  state: SystemAlertsEvalState
  entries: Map<string, SystemAlertsPosition>
}

/**
 * 防御式读取 `system_alerts` 载荷：`ready = payload !== null && payload.positions_ready === true`。
 * `ready !== true` 时**忽略** `positions`（即使防御性带行也不采信），不生成合成行。
 */
function readAlertsPayload(payload: SystemAlertsPayload | null): AlertsRead {
  const state = systemAlertsEvalState(payload)
  if (state !== 'ready') return { state, entries: new Map() }
  const raw: unknown = payload
  const entries = new Map<string, SystemAlertsPosition>()
  if (isRecord(raw) && Array.isArray(raw.positions)) {
    for (const item of raw.positions) {
      if (!isValidPositionEntry(item)) continue
      const key = `${item.account_id}|${item.instrument_id}`
      if (!entries.has(key)) entries.set(key, item)
    }
  }
  return { state, entries }
}

/** 策略净仓 / 持仓差值两列的派生字段 */
interface EvaluationView {
  diffState: PositionDiffState
  strategyNetText: string
  strategyNetClass: string
  strategyNetTitle: string
  diffText: string
  diffClass: string
  diffWarning: boolean
  diffTitle: string
}

/** 不可判定（未到达 / 未就绪 / 缺失 / 无快照 / 差值不可算）：两列 —、cell-muted、无预警 */
function unavailableEvaluation(title: string): EvaluationView {
  return {
    diffState: 'unknown',
    strategyNetText: TD_UNAVAILABLE_TEXT,
    strategyNetClass: 'cell-muted',
    strategyNetTitle: title,
    diffText: TD_UNAVAILABLE_TEXT,
    diffClass: 'cell-muted',
    diffWarning: false,
    diffTitle: title,
  }
}

/** 逐条评估条目 → 两列展示（状态树见 #1128 issue 拍板；以数值为准，不宣称匹配） */
function evaluateEntry(entry: SystemAlertsPosition): EvaluationView {
  if (entry.status === 'unknown') {
    return unavailableEvaluation(TITLE_ENTRY_UNKNOWN)
  }
  const unknownDirection = entry.unknown_direction === true
  if ((entry.status === 'mismatched' && unknownDirection)
    || (entry.position_diff === null && entry.status === 'mismatched')) {
    // Unknown 方向 / 无法拆分多空：策略净仓是有效数值，差值不可判定按警示呈现（不折算 0）
    return {
      diffState: 'unknown-direction',
      strategyNetText: formatSignedVolume(entry.strategy_net),
      strategyNetClass: '',
      strategyNetTitle: TITLE_STRATEGY,
      diffText: TD_UNAVAILABLE_TEXT,
      diffClass: 'position-diff-warning',
      diffWarning: true,
      diffTitle: TITLE_UNKNOWN_DIRECTION,
    }
  }
  if (entry.position_diff === null) {
    return unavailableEvaluation(TITLE_DIFF_NULL)
  }
  if (entry.position_diff === 0) {
    return {
      diffState: 'matched',
      strategyNetText: formatSignedVolume(entry.strategy_net),
      strategyNetClass: '',
      strategyNetTitle: TITLE_STRATEGY,
      diffText: '0',
      diffClass: '',
      diffWarning: false,
      diffTitle: TITLE_MATCHED,
    }
  }
  const diffText = formatSignedVolume(entry.position_diff)
  return {
    diffState: 'mismatch',
    strategyNetText: formatSignedVolume(entry.strategy_net),
    strategyNetClass: '',
    strategyNetTitle: TITLE_STRATEGY,
    diffText,
    diffClass: entry.position_diff > 0 ? 'diff-pos' : 'diff-neg',
    diffWarning: true,
    diffTitle: `策略净仓 − 账户净仓 = ${diffText}（正=需买、负=需卖）`,
  }
}

/** 实际分组行的账户净仓字段（逐字沿用既有展示 / 着色 / tooltip 口径：#367 未知方向显示「未知」而非 0） */
function actualAccountNet(group: TdPositionGroup): Pick<
  DashboardPositionRow,
  'accountNetValue' | 'accountNetText' | 'accountNetClass' | 'accountNetTitle'
> {
  if (group.hasUnknownDirection) {
    return {
      accountNetValue: group.netVolume,
      accountNetText: '未知',
      accountNetClass: 'cell-muted',
      accountNetTitle: TITLE_ACTUAL_NET_UNKNOWN,
    }
  }
  return {
    accountNetValue: group.netVolume,
    accountNetText: formatSignedVolume(group.netVolume),
    accountNetClass: netVolumeClass(group.netVolume),
    accountNetTitle: '',
  }
}

/**
 * 合并实际持仓分组与 `system_alerts.positions`（#1128）。
 *
 * @param groups 实际持仓分组（一行 = 一个 (account_id, instrument_id)）
 * @param payload 评估载荷；`null` = 尚未到达
 * @param visibleAccounts `null` = 全选；非 null = 仅这些账户的合成行可见（实际行不过滤）
 * @returns 按 (account_id, instrument_id) 字符串升序稳定排序的行集合
 */
export function mergeDashboardPositionRows(
  groups: readonly TdPositionGroup[],
  payload: SystemAlertsPayload | null,
  visibleAccounts: ReadonlySet<string> | null,
): DashboardPositionRow[] {
  const alerts = readAlertsPayload(payload)
  const rows: DashboardPositionRow[] = []
  const seenActual = new Set<string>()

  for (const group of groups) {
    const key = `${group.account_id}|${group.instrument_id}`
    if (seenActual.has(key)) continue
    seenActual.add(key)
    const entry = alerts.state === 'ready' ? (alerts.entries.get(key) ?? null) : null
    let evaluation: EvaluationView
    if (alerts.state === 'pending') evaluation = unavailableEvaluation(TITLE_PENDING)
    else if (alerts.state === 'not-ready') evaluation = unavailableEvaluation(TITLE_NOT_READY)
    else if (entry === null) evaluation = unavailableEvaluation(TITLE_MISSING)
    else evaluation = evaluateEntry(entry)
    rows.push({
      key,
      kind: 'actual',
      account_id: group.account_id,
      instrument_id: group.instrument_id,
      group,
      entry,
      ...evaluation,
      ...actualAccountNet(group),
      detailTexts: positionDetailTexts(group),
    })
  }

  if (alerts.state === 'ready') {
    for (const [key, entry] of alerts.entries) {
      if (seenActual.has(key)) continue
      if (visibleAccounts !== null && !visibleAccounts.has(entry.account_id)) continue
      let accountNetValue: number | null = null
      let accountNetText: string = TD_UNAVAILABLE_TEXT
      let accountNetClass = 'cell-muted'
      let accountNetTitle = TITLE_SYNTHETIC_NET_UNKNOWN
      if (entry.status !== 'unknown' && entry.actual_net !== null) {
        accountNetValue = entry.actual_net
        accountNetText = formatSignedVolume(entry.actual_net)
        accountNetClass = ''
        accountNetTitle = ''
      }
      rows.push({
        key,
        kind: 'synthetic',
        account_id: entry.account_id,
        instrument_id: entry.instrument_id,
        group: null,
        entry,
        ...evaluateEntry(entry),
        accountNetValue,
        accountNetText,
        accountNetClass,
        accountNetTitle,
        detailTexts: Array.from({ length: TD_POSITION_DETAIL_COLUMNS.length }, () => TD_UNAVAILABLE_TEXT),
      })
    }
  }

  rows.sort((a, b) => {
    if (a.account_id !== b.account_id) return a.account_id < b.account_id ? -1 : 1
    if (a.instrument_id !== b.instrument_id) return a.instrument_id < b.instrument_id ? -1 : 1
    return 0
  })
  return rows
}

/**
 * 「隐藏匹配行」过滤（#1128；不修改输入）：
 * - 实际行保留既有语义：`group.netVolume !== 0 || group.hasUnknownDirection` 才保留；
 * - 合成行仅隐藏 `diffState === 'matched'` 的行（mismatch / unknown / unknown-direction 保留）。
 */
export function filterVisiblePositionRows(
  rows: readonly DashboardPositionRow[],
  hideMatched: boolean,
): DashboardPositionRow[] {
  if (!hideMatched) return [...rows]
  return rows.filter((row) => {
    if (row.kind === 'actual') {
      return row.group !== null && (row.group.netVolume !== 0 || row.group.hasUnknownDirection)
    }
    return row.diffState !== 'matched'
  })
}
