import { defineStore } from 'pinia'
import { ref } from 'vue'
import type {
  SystemAlertsCheck,
  SystemAlertsChecks,
  SystemAlertsIssue,
  SystemAlertsPayload,
} from '@/types/generated'

// 契约 webui-ws §2.6：dzweb 后台评估结果的全量载荷镜像。
// - 镜像域 `system_alerts` 固定挂载实例 `dztraderd`；同名 WS 消息 `system_alerts` 与连接
//   `snapshot` 的 `dztraderd.system_alerts` 共用同一形状（快照与增量同形、全量替换、幂等）。
// - payload 初值 null = 尚未收到任何 payload；首条到达前不参与顶栏服务徽章合并
//   （保持既有仅进程状态聚合）由 Topbar 消费方保证。
// - applyPayload 严格形状校验后才写入：合法则整份替换（不合并、不重算任何字段），
//   非法忽略并保留旧值、不 throw；重连由 snapshot 恢复最近一份。

const CHECK_LEVELS: ReadonlySet<string> = new Set(['normal', 'warn', 'unknown'])
const ISSUE_LEVELS: ReadonlySet<string> = new Set(['warn', 'unknown'])

function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === 'object' && value !== null && !Array.isArray(value)
}

function isValidIssue(value: unknown): value is SystemAlertsIssue {
  if (!isRecord(value)) return false
  return (
    typeof value.key === 'string' &&
    typeof value.level === 'string' &&
    ISSUE_LEVELS.has(value.level) &&
    typeof value.text === 'string'
  )
}

function isValidCheck(value: unknown): value is SystemAlertsCheck {
  if (!isRecord(value)) return false
  if (typeof value.level !== 'string' || !CHECK_LEVELS.has(value.level)) return false
  if (!Array.isArray(value.issues)) return false
  return value.issues.every(isValidIssue)
}

function isValidChecks(value: unknown): value is SystemAlertsChecks {
  if (!isRecord(value)) return false
  // 契约 §2.6：md/td/stg 三项始终全量出现，不省略
  return isValidCheck(value.md) && isValidCheck(value.td) && isValidCheck(value.stg)
}

function isValidPayload(value: unknown): value is SystemAlertsPayload {
  if (!isRecord(value)) return false
  if (typeof value.evaluated_at !== 'number' || !Number.isFinite(value.evaluated_at)) return false
  if (typeof value.positions_ready !== 'boolean') return false
  // positions_reason 可选：存在时必须是 string（positions_ready=true 时省略）
  if (value.positions_reason !== undefined && typeof value.positions_reason !== 'string') return false
  if (!Array.isArray(value.positions)) return false
  return isValidChecks(value.checks)
}

export const useSystemAlertsStore = defineStore('systemAlerts', () => {
  const payload = ref<SystemAlertsPayload | null>(null)

  // 契约 webui-ws §2.6：合法载荷整份替换写入（幂等）；非法载荷忽略并保留旧值，返回 false
  function applyPayload(raw: unknown): boolean {
    if (!isValidPayload(raw)) return false
    payload.value = raw
    return true
  }

  return { payload, applyPayload }
})
