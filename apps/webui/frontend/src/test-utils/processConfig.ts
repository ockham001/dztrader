// process_config 契约形状的测试夹具（契约 process ProcessConfig 全量角色）：
// 各 spec 只保留与用例相关的 override，避免同一夹具在多处复制后漂移。
import type {
  NonStrategyProcessConfig, ProcessRestartPolicy, StrategyProcessConfig,
} from '@/types/generated'

/** 自动重启策略默认值（三个子字段缺一不可；backoff_sec 取契约/主进程默认 5） */
export function defaultRestartPolicy(): ProcessRestartPolicy {
  return { enabled: false, max_attempts: 0, backoff_sec: 5 }
}

/** 策略条目全量配置（category="strategy" + 九个必填字段）；可选 python/config_path/readme_path/logs_dir 缺省即未登记 */
export function strategyConfig(
  overrides: Partial<StrategyProcessConfig> = {},
): StrategyProcessConfig {
  return {
    category: 'strategy',
    exe: '/data/stg_demo',
    kind: 'native',
    work_dir: '/data',
    md_source: 'dzmd_ctp',
    enabled: false,
    args: [],
    env: {},
    restart: defaultRestartPolicy(),
    ...overrides,
  }
}

/** 非策略条目全量配置（args/env/restart 必填，display_name 可选；不得携带策略专用字段） */
export function nonStrategyConfig(
  overrides: Partial<NonStrategyProcessConfig> = {},
): NonStrategyProcessConfig {
  return {
    args: [],
    env: {},
    restart: defaultRestartPolicy(),
    ...overrides,
  }
}
