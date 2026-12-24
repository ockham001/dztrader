/**
 * 顶栏服务徽章（MD / TD / STG）的合并与明细模型（#1127；契约 webui-ws §2.6 / §5 第 25 条）。
 *
 * 职责集中在纯函数里，组件只负责渲染与交互：
 * - 保留前端对进程状态的即时聚合（Running 正常 / Starting、Stopping 警告 /
 *   Stopped、Crashed 故障 / 无匹配进程未知，与 #199 同口径）；
 * - 首条 `system_alerts` 到达后，把对应后端检查合并进来，优先级
 *   `danger > warn > unknown > normal`；`unknown` 不得被进程的 `normal` 冒充；
 * - 明细面板所需的进程行 / 后端 issues / 正常与未知说明一次算好。
 *
 * 注意：检查级别与 issues 全部来自后端 dzweb 评估（前端不重算）；本模块只做展示合并。
 */
import type { ProcessCategory } from '@/composables/processNaming'
import { processStateLevel, processStateText, type ProcessLevel } from '@/composables/useProcessState'
import { worstResourceLevel } from '@/composables/useResourceLevel'
import type {
  SystemAlertsCheckLevel,
  SystemAlertsIssue,
  SystemAlertsPayload,
} from '@/types/generated'

export type ServiceId = 'resMd' | 'resTd' | 'resStg'
export type ServiceCategory = Extract<ProcessCategory, 'md' | 'td' | 'strategy'>
export type ServiceCheckKey = 'md' | 'td' | 'stg'

export interface ServiceDefinitionView {
  /** DOM 锚点 id（#199 要求保留，供测试 / E2E 断言） */
  id: ServiceId
  label: string
  /** 进程类别（判定规则唯一实现见 composables/processNaming.ts；策略以 process_config category 判据） */
  category: ServiceCategory
  /** 中文服务名（GLOSSARY 术语：行情源 / 交易接口 / 策略） */
  name: string
  /** `system_alerts.checks` 中对应的检查键 */
  checkKey: ServiceCheckKey
}

export const TOPBAR_SERVICE_DEFINITIONS: readonly ServiceDefinitionView[] = [
  { id: 'resMd', label: 'MD', category: 'md', name: '行情源', checkKey: 'md' },
  { id: 'resTd', label: 'TD', category: 'td', name: '交易接口', checkKey: 'td' },
  { id: 'resStg', label: 'STG', category: 'strategy', name: '策略', checkKey: 'stg' },
]

/** 四态统一文案：normal 正常 / warn 警告 / danger 故障 / unknown 未知。
 * 服务徽章（含进程行、后端检查与 issue）与明细面板共用这一份词表。 */
export const LEVEL_TEXT: Record<ProcessLevel, string> = {
  normal: '正常',
  warn: '警告',
  danger: '故障',
  unknown: '未知',
}

/** 合并优先级 danger > warn > unknown > normal（#1127 / 契约 webui-ws §5 第 25 条） */
const MERGE_RANK: Record<ProcessLevel, number> = {
  normal: 0,
  unknown: 1,
  warn: 2,
  danger: 3,
}

/**
 * 进程聚合结果与后端检查级别的合并。
 * `checkLevel === null` = 尚未收到首条 `system_alerts` / 无对应检查 → 保持进程聚合结果，
 * 不改变既有仅进程状态行为。检查结果只有 normal / warn / unknown（无 danger）。
 */
export function mergeServiceLevels(
  processLevel: ProcessLevel,
  checkLevel: SystemAlertsCheckLevel | null,
): ProcessLevel {
  if (checkLevel === null) return processLevel
  return MERGE_RANK[checkLevel] > MERGE_RANK[processLevel] ? checkLevel : processLevel
}

export interface ServiceProcessInput {
  name: string
  state: string | null
  /** 镜像中的状态说明 / 失败原因（ProcessStatusPayload.message；缺省或空白视为无） */
  message?: string | null
}

export interface ServiceProcessRow {
  name: string
  stateText: string
  level: ProcessLevel
  levelText: string
  /** 进程失败 / 状态原因（中文或后端原因串）；无说明时为 null */
  reason: string | null
}

export interface ServiceDetailModel {
  id: ServiceId
  label: string
  name: string
  checkKey: ServiceCheckKey
  /** 最终展示级别 = 进程聚合与后端检查合并结果（四态） */
  level: ProcessLevel
  levelText: string
  /** 面板顶部概述：normal 说明正常，unknown 指向下方原因 */
  summaryText: string
  /** 悬停说明：既有进程文案；首条 system_alerts 到达后追加后端检查级别与 issues 摘要 */
  title: string
  /** 控件可访问名（保持既有服务标识并带当前状态：`行情源（MD）状态：正常`） */
  ariaLabel: string
  processLevel: ProcessLevel
  processRows: ServiceProcessRow[]
  /** 无匹配进程时的未知原因（等待镜像 / 无对应进程）；有进程时为 null */
  processUnknownReason: string | null
  checkArrived: boolean
  checkLevel: SystemAlertsCheckLevel | null
  checkLevelText: string
  checkIssues: SystemAlertsIssue[]
  checkNormal: boolean
  /** 首条载荷未到达时的说明；到达后为 null */
  checkPendingReason: string | null
  /** 后端检查为 unknown 且 issues 为空时的兜底说明；否则 null */
  checkUnknownReason: string | null
}

const PROCESS_UNKNOWN_WAITING = '等待进程状态镜像'
const PROCESS_UNKNOWN_NO_PROCESS = '无对应进程'
const CHECK_PENDING_REASON = '尚未收到后端检查结果（首条 system_alerts 到达前仅按进程状态显示）'
const CHECK_UNKNOWN_NO_DETAIL = '后端检查结果为未知（未提供原因说明）'

/**
 * 为单个服务生成徽章与明细面板所需的完整展示模型。
 *
 * @param processes 已按服务类别过滤后的进程状态（前端即时聚合的输入）
 * @param hasAnyProcessStatus 是否已收到任何进程状态镜像（区分「等待镜像」与「无对应进程」）
 * @param payload 当前 system_alerts 载荷；null = 首条尚未到达，后端检查不参与合并
 */
export function buildServiceDetail(
  def: ServiceDefinitionView,
  processes: readonly ServiceProcessInput[],
  hasAnyProcessStatus: boolean,
  payload: SystemAlertsPayload | null,
): ServiceDetailModel {
  const processRows: ServiceProcessRow[] = processes.map((proc) => {
    const level = processStateLevel(proc.state)
    const reason = typeof proc.message === 'string' && proc.message.trim() !== ''
      ? proc.message.trim()
      : null
    return {
      name: proc.name,
      stateText: processStateText(proc.state),
      level,
      levelText: LEVEL_TEXT[level],
      reason,
    }
  })

  // 多进程取「最差等级」与资源徽章共用 worstResourceLevel；unknown 不参与取最差，
  // 全部不可判读 / 无匹配进程时保持中性未知（既有 #199 口径，不得默认绿）。
  const worstProcess = worstResourceLevel(
    processRows.map((row) => (row.level === 'unknown' ? null : row.level)),
  )
  const processLevel: ProcessLevel = worstProcess ?? 'unknown'
  const processUnknownReason = processRows.length > 0
    ? null
    : hasAnyProcessStatus ? PROCESS_UNKNOWN_NO_PROCESS : PROCESS_UNKNOWN_WAITING

  // 载荷由 store 做形状校验后才写入；这里仍按可选防御，未到达时 check = null。
  const check = payload ? payload.checks[def.checkKey] : null
  const checkArrived = check !== null
  const checkLevel: SystemAlertsCheckLevel | null = check ? check.level : null
  const checkIssues: SystemAlertsIssue[] = check ? check.issues : []
  const checkNormal = checkLevel === 'normal'
  const checkPendingReason = checkArrived ? null : CHECK_PENDING_REASON
  const checkUnknownReason = checkLevel === 'unknown' && checkIssues.length === 0
    ? CHECK_UNKNOWN_NO_DETAIL
    : null

  const level = mergeServiceLevels(processLevel, checkLevel)

  // 进程部分沿用 #199 的悬停文案（首条 system_alerts 到达前 title 与既有行为逐字一致）；
  // 后端检查到达后追加其级别与 issues 摘要（issue.text 为后端下发的中文文案）。
  const processTitle = processRows.length === 0
    ? `${def.name}状态未知（${processUnknownReason}）`
    : `${def.name}：${processRows.map((row) => `${row.name} ${row.stateText}`).join('；')}`
  let title = processTitle
  if (checkArrived && checkLevel !== null) {
    const issuesText = checkIssues.length > 0
      ? `（${checkIssues.map((issue) => issue.text).join('；')}）`
      : ''
    title += `；后端检查：${LEVEL_TEXT[checkLevel]}${issuesText}`
  }

  const ariaLabel = `${def.name}（${def.label}）状态：${LEVEL_TEXT[level]}`
  const summaryText = level === 'normal'
    ? checkArrived
      ? '正常：进程状态与后端检查均无异常'
      : '进程状态正常（后端检查尚未到达，暂不参与合并）'
    : level === 'warn'
      ? '存在警告项，详见下方明细'
      : level === 'danger'
        ? '存在故障进程，详见下方明细'
        : '状态未知，原因见下方明细'

  return {
    id: def.id,
    label: def.label,
    name: def.name,
    checkKey: def.checkKey,
    level,
    levelText: LEVEL_TEXT[level],
    summaryText,
    title,
    ariaLabel,
    processLevel,
    processRows,
    processUnknownReason,
    checkArrived,
    checkLevel,
    checkLevelText: checkLevel ? LEVEL_TEXT[checkLevel] : '未到达',
    checkIssues,
    checkNormal,
    checkPendingReason,
    checkUnknownReason,
  }
}
