// 进程名类别判定的唯一实现：日志页进程类型推导（stores/logs.ts deriveType）、
// 顶栏服务徽章聚合（components/layout/Topbar.vue，#199）与下单板策略候选
// （composables/orderTicket.ts，#1005）共用。
// 此前多处各写一套前缀判断，已出现漂移（`dzmd` vs `dzmd_`），故收敛到本模块。
//
// 命名规则见总则 §5：主进程 `dztraderd`、行情网关 `dzmd_*`、交易网关 `dztd_*`、
// 系统监控 `dzsysmon`。策略条目不再按进程名前缀判定：契约 process ProcessConfig
// 规定 `category == "strategy"` 是策略条目的唯一判据（#1005）；`stg.<name>` 只是
// 内部通道身份，不是进程名判据，`stg_demo` 只是策略 ID 示例。策略 ID 即
// process_config 条目的 name。dzweb 可重命名部署、无法用名字模式判定，
// 故不在本函数返回类别，由调用方按 system.isSelf 单独判定。
import type { ProcessRestartPolicy, StrategyProcessConfig } from '@/types/generated'

export type ProcessCategory = 'master' | 'md' | 'td' | 'sysmon' | 'strategy' | 'unknown'

function isStringRecord(value: unknown): value is Record<string, string> {
  return typeof value === 'object' && value !== null && !Array.isArray(value)
    && Object.values(value as Record<string, unknown>).every(v => typeof v === 'string')
}

function isRestartPolicy(value: unknown): value is ProcessRestartPolicy {
  if (typeof value !== 'object' || value === null || Array.isArray(value)) return false
  const r = value as Record<string, unknown>
  return typeof r.enabled === 'boolean'
    && typeof r.max_attempts === 'number' && Number.isInteger(r.max_attempts) && r.max_attempts >= 0
    && typeof r.backoff_sec === 'number' && Number.isInteger(r.backoff_sec) && r.backoff_sec >= 0
}

function isOptionalString(value: unknown): boolean {
  return value === undefined || typeof value === 'string'
}

/**
 * 策略条目的唯一判据：process_config 条目 `category == "strategy"`（契约 process ProcessConfig）；
 * 作为类型谓词，同时校验策略全量必填字段形状，避免把缺字段的畸形条目收窄成 StrategyProcessConfig。
 */
export function isStrategyConfig(config: unknown): config is StrategyProcessConfig {
  if (typeof config !== 'object' || config === null || Array.isArray(config)) return false
  const c = config as Record<string, unknown>
  if (c.category !== 'strategy') return false
  if (typeof c.exe !== 'string' || typeof c.work_dir !== 'string' || typeof c.md_source !== 'string') {
    return false
  }
  if (c.kind !== 'native' && c.kind !== 'python') return false
  if (typeof c.enabled !== 'boolean') return false
  if (!Array.isArray(c.args) || !c.args.every(v => typeof v === 'string')) return false
  if (!isStringRecord(c.env) || !isRestartPolicy(c.restart)) return false
  return isOptionalString(c.python) && isOptionalString(c.config_path)
    && isOptionalString(c.readme_path) && isOptionalString(c.logs_dir)
}

export function processCategory(name: string, config?: unknown): ProcessCategory {
  if (isStrategyConfig(config)) return 'strategy'
  if (name === 'dztraderd') return 'master'
  if (name.startsWith('dzmd_')) return 'md'
  if (name.startsWith('dztd_')) return 'td'
  if (name === 'dzsysmon') return 'sysmon'
  return 'unknown'
}
