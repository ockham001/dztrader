/**
 * useSyncToggle — 服务端驱动开关/复选/单选的共享非乐观回滚逻辑（#1377）
 *
 * 点击由原生控件先改 DOM checked；这里立刻把它回滚到当前 `modelValue`（权威镜像），
 * 再在非 pending/disabled 时发出请求值。服务端确认后父组件才更新 `modelValue`，
 * 失败/超时保持原状态。`SyncSwitch` / `SyncCheckbox` / `SyncRadio` 共用同一实现，
 * 避免三份 guard 漂移。
 */

export interface SyncToggleState {
  modelValue: boolean
  pending?: boolean
  disabled?: boolean
}

export interface SyncToggleOptions {
  /** 回滚 DOM checked 之后、发 change 之前调用（SyncRadio 用来恢复同组原选中项） */
  afterRollback?: (target: HTMLInputElement) => void
}

export function useSyncToggle(
  props: SyncToggleState,
  emitChange: (value: boolean) => void,
  options: SyncToggleOptions = {},
): { onToggle: (e: Event) => void } {
  function onToggle(e: Event): void {
    const target = e.target as HTMLInputElement
    const next = target.checked
    // 不让原生 checkbox/radio 立即改变 — 等待父组件更新 v-model（服务端确认后才切）
    target.checked = props.modelValue
    options.afterRollback?.(target)
    if (props.pending || props.disabled) return
    emitChange(next)
  }
  return { onToggle }
}
