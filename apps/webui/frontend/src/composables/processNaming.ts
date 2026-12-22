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
import type { StrategyProcessConfig } from '@/types/generated'

export type ProcessCategory = 'master' | 'md' | 'td' | 'sysmon' | 'strategy' | 'unknown'

/** 策略条目的唯一判据：process_config 条目 `category == "strategy"`（契约 process ProcessConfig） */
export function isStrategyConfig(config: unknown): config is StrategyProcessConfig {
  return typeof config === 'object' && config !== null && !Array.isArray(config)
    && (config as { category?: unknown }).category === 'strategy'
}

export function processCategory(name: string, config?: unknown): ProcessCategory {
  if (isStrategyConfig(config)) return 'strategy'
  if (name === 'dztraderd') return 'master'
  if (name.startsWith('dzmd_')) return 'md'
  if (name.startsWith('dztd_')) return 'td'
  if (name === 'dzsysmon') return 'sysmon'
  return 'unknown'
}
