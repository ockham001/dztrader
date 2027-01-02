/**
 * 分段控件与页签共享的「点击是否应触发选中」守卫（#1378 唯一实现）。
 *
 * `SegmentedControl` 与 `Tabs` 是同一控件族的两个薄组件，共享同一条 emit 契约：
 * 组级禁用、项级禁用、点击当前值都不 emit `update:modelValue`。两处各写一份守卫
 * 会漂移（只改一边的禁用判定就会让两个组件行为分叉），所以抽成这个无状态纯函数；
 * 组件自身只负责渲染与选中态（`is-active` / `aria-pressed`）。
 */
export interface SelectableOption<T extends string | number> {
  value: T
  disabled?: boolean
}

/** 点击该选项是否应触发选中：组禁用 / 项禁用 / 已是当前值均返回 false */
export function shouldEmitSelection<T extends string | number>(
  option: SelectableOption<T>,
  current: T,
  groupDisabled: boolean,
): boolean {
  if (groupDisabled) return false
  if (option.disabled === true) return false
  return option.value !== current
}
