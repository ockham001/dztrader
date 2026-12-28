/**
 * 冻结列 sticky 偏移 helper（#1231 持仓表 / #1232 委托、资金表复用）。
 *
 * 冻结列按渲染顺序从最左开始连续排列：每列的 `left` 偏移 = 前面所有冻结列宽度之和。
 * 本模块只负责把「按渲染顺序的冻结列宽度列表」变成偏移与内联样式变量；
 * `dashboard.css` 的 `.frozen { left: var(--frozen-column-offset, 0px) }` 消费它。
 * 宽度来源可以是共享列宽引擎的 `columnWidthOf`（#1231 固定核心列已纳入同一引擎，
 * 拖拽 / 键盘调整宽度后偏移随之变化）。
 *
 * 非有限值 / 负数按 0 计，避免 `NaNpx` / 负偏移写出非法 CSS。
 */
import type { CSSProperties } from 'vue'

/** 冻结列偏移的内联 CSS 自定义属性名（CSS 侧 `left: var(--frozen-column-offset, 0px)`） */
export const FROZEN_COLUMN_OFFSET_VAR = '--frozen-column-offset'

/** 按渲染顺序的冻结列宽度列表 → 每列 sticky left 偏移（首列 0，后列累计前序列宽；非有限/负数按 0 计） */
export function frozenColumnOffsets(widths: readonly number[]): number[] {
  const offsets: number[] = []
  let total = 0
  for (const width of widths) {
    offsets.push(total)
    total += Number.isFinite(width) && width > 0 ? width : 0
  }
  return offsets
}

/** 冻结列偏移内联样式：`{ '--frozen-column-offset': '<n>px' }`（非有限/负数收敛为 0） */
export function frozenColumnOffsetStyle(offsetPx: number): CSSProperties {
  const normalized = Number.isFinite(offsetPx) && offsetPx > 0 ? offsetPx : 0
  return { [FROZEN_COLUMN_OFFSET_VAR]: `${normalized}px` } as CSSProperties
}
