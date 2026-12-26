/**
 * `StatusIndicator` 的**唯一**状态判定与文案推导（#1175 从组件里抽出）。
 *
 * 为什么抽成纯函数：仪表盘资金表的列宽测量 / 截断 title 需要与 `StatusIndicator` 实际渲染
 * 的文案逐字一致（表头 + 已加载行内容测宽）；若两边各写一份优先级映射，组件口径一改，列宽与
 * title 就静默漂移（review-checklist §2.4「同一事实两处定义」）。组件与 `DashboardView` 共用
 * 本模块。
 *
 * 口径（#509 / 契约 progress）：
 * - `failed` 是调用方给的语义结论，优先级最高（失败态下 current/max 停在失败阶段，数值映射
 *   会说成「进行中」）；
 * - `max <= min`（含 max == 0）为不确定进度，current 忽略，文案走 loading；
 * - 文本源：失败态 → failedText；其余态后端 `desc` 优先（阶段文案）；未提供 desc 时按状态
 *   回落调用方三态固定文案；不确定进度复用 loading 文案。
 */

export type StatusIndicatorState = 'idle' | 'loading' | 'done' | 'failed' | 'indeterminate'

/** 状态判定与文案所需的全部输入（组件 props / 资金行登录态视图都能直接映射） */
export interface StatusIndicatorInput {
  current: number
  max: number
  min: number
  desc?: string
  idleText: string
  loadingText: string
  doneText: string
  failedText: string
  failed: boolean
}

/** 数值 / 失败结论 → 状态（failed 优先于数值区间） */
export function statusIndicatorState(input: Pick<
  StatusIndicatorInput,
  'current' | 'max' | 'min' | 'failed'
>): StatusIndicatorState {
  if (input.failed) return 'failed'
  if (input.max <= input.min) return 'indeterminate'
  if (input.current <= input.min) return 'idle'
  if (input.current >= input.max) return 'done'
  return 'loading'
}

/** 状态 + 文案输入 → 实际展示文本（与 StatusIndicator 的 `.ds-status__text` 同源） */
export function statusIndicatorText(input: StatusIndicatorInput): string {
  const state = statusIndicatorState(input)
  if (state === 'failed') return input.failedText
  if (input.desc) return input.desc
  if (state === 'idle') return input.idleText
  if (state === 'done') return input.doneText
  return input.loadingText
}
