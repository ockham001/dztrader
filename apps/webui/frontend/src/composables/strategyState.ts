// 策略展示态映射（契约 rest §4「策略页与策略控制台」）：
// 同一事实的展示映射只在这里定义，其它地方只消费本函数，不得复制映射表。
//
// 映射表（由后端权威字段 enabled + state + restart_pending 推导）：
//   Running                      → 运行中
//   Starting                     → 启动中（等待行情源）
//   Stopping                     → 停止中
//   Crashed && restart_pending   → 等待重启（重启中）
//   Crashed && !restart_pending  → 已崩溃
//   Stopped && enabled=true      → 已退出
//   Stopped && enabled=false     → 已停止
// 展示始终带文本标签（颜色只是辅助，不是唯一指示）。
export type StrategyStateTone = 'success' | 'warning' | 'danger' | 'neutral'

export interface StrategyStateDisplay {
  /** 稳定键，供样式/测试定位（不参与展示） */
  key: string
  /** 中文文本标签（必须是可见文本，不能只靠颜色） */
  text: string
  /** 语义等级，映射到 ds-tag--success / warning / danger / 默认中性 */
  tone: StrategyStateTone
}

/** 语义等级 → `ds-tag` 修饰类（中性返回空串）：两个视图唯一共用，避免重复映射。 */
export function strategyStateTagClass(tone: StrategyStateTone): string {
  if (tone === 'success') return 'ds-tag--success'
  if (tone === 'warning') return 'ds-tag--warning'
  if (tone === 'danger') return 'ds-tag--danger'
  return ''
}

export function strategyStateDisplay(
  state: string | null | undefined,
  enabled: boolean,
  restartPending: boolean,
): StrategyStateDisplay {
  if (state === 'Running') {
    return { key: 'running', text: '运行中', tone: 'success' }
  }
  if (state === 'Starting') {
    return { key: 'starting', text: '启动中（等待行情源）', tone: 'warning' }
  }
  if (state === 'Stopping') {
    return { key: 'stopping', text: '停止中', tone: 'warning' }
  }
  if (state === 'Crashed') {
    if (restartPending) {
      return { key: 'restarting', text: '等待重启（重启中）', tone: 'warning' }
    }
    return { key: 'crashed', text: '已崩溃', tone: 'danger' }
  }
  if (state === 'Stopped') {
    if (enabled) {
      return { key: 'exited', text: '已退出', tone: 'warning' }
    }
    return { key: 'stopped', text: '已停止', tone: 'neutral' }
  }
  return { key: 'unknown', text: state ? `未知（${state}）` : '未知', tone: 'neutral' }
}
