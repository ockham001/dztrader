/**
 * 策略控制台入口接缝（#1007）。
 *
 * #1007 只落入口状态；浮窗宿主与历史回看由 #1010 接管本状态，实时输出与订阅由 #1012
 * 落地，不新建第二套实现。
 *
 * 与下单板（composables/useOrderTicket.ts）同一模式：入口（仪表盘策略面板行）与宿主
 * 分属两棵组件树，打开目标经模块级 ref 传递。仪表盘只对管理员调用
 * `openStrategyConsole(id)`；非管理员由调用点给可见的无权限提示，不写本状态。
 * 单实例语义：打开另一策略即覆盖 `targetStrategyId`；`closeStrategyConsole()` 清空。
 */
import { ref } from 'vue'
import type { Ref } from 'vue'

/** 当前控制台目标策略 ID；null = 未打开 */
export const targetStrategyId = ref<string | null>(null)

/** 入口：设置当前策略控制台目标（管理员调用；空串忽略） */
export function openStrategyConsole(id: string): void {
  if (!id) return
  targetStrategyId.value = id
}

/** 关闭：清空当前策略控制台目标 */
export function closeStrategyConsole(): void {
  targetStrategyId.value = null
}

/** 测试专用：清空模块级单例状态（跨用例泄漏防护） */
export function resetStrategyConsoleForTest(): void {
  targetStrategyId.value = null
}

export function useStrategyConsole() {
  return {
    targetStrategyId: targetStrategyId as Readonly<Ref<string | null>>,
    openStrategyConsole,
    closeStrategyConsole,
  }
}
