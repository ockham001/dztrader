/**
 * 策略控制台入口状态（#1007 入口接缝；#1010 控制台浮窗与历史回看接管）。
 *
 * 实时输出与订阅由 #1012 落地，不新建第二套实现。
 *
 * 与下单板（composables/useOrderTicket.ts）同一模式：入口（仪表盘策略面板行、策略页
 * 管理员行操作）与宿主分属两棵组件树，打开目标经模块级 ref 传递。仪表盘入口对非管理员
 * 由调用点给可见的无权限提示；策略页管理员行操作按钮对非管理员不渲染；两处都不写本状态。
 * 单实例语义：打开另一策略即覆盖 `targetStrategyId`；`closeStrategyConsole()` 清空。
 *
 * **独立性（#1010）**：本模块不读写 `useFloatingWindow` / `useOrderTicket` 的模块级单例；
 * 控制台浮窗的打开状态完全由本模块的 `targetStrategyId` 派生（`isOpen`），宿主
 * `StrategyConsoleHost.vue` 独立挂载并复用自己的浮窗实例与位置记忆 scope。
 */
import { computed, ref } from 'vue'
import type { Ref } from 'vue'
import { positionKeyFor, sizeKeyFor, type FloatingTier, type Size } from './floatingWindow'

/** 控制台浮窗尺寸（对比下单板更宽，容纳完整历史原文与分页按钮） */
export const STRATEGY_CONSOLE_WINDOW_SIZE: Size = { width: 560, height: 600 }

/** 控制台浮窗位置记忆的独立 scope（与下单板 `dzfloating` 隔离） */
export const STRATEGY_CONSOLE_STORAGE_SCOPE = 'dzstrategyconsole'

/** 当前控制台目标策略 ID；null = 未打开 */
export const targetStrategyId = ref<string | null>(null)

/** 控制台是否打开（由独立目标派生，不触碰 useFloatingWindow 的打开状态） */
export const isOpen = computed<boolean>(() => targetStrategyId.value !== null)

/** 入口：设置当前策略控制台目标（管理员调用；空串忽略） */
export function openStrategyConsole(id: string): void {
  if (!id) return
  targetStrategyId.value = id
}

/** 关闭：清空当前策略控制台目标 */
export function closeStrategyConsole(): void {
  targetStrategyId.value = null
}

/** 测试专用：清空模块级单例状态与控制台位置 / 尺寸记忆（跨用例泄漏防护） */
export function resetStrategyConsoleForTest(): void {
  targetStrategyId.value = null
  if (typeof localStorage !== 'undefined') {
    try {
      for (const tier of ['base', 'sm', 'md', 'lg', 'xl'] as FloatingTier[]) {
        localStorage.removeItem(positionKeyFor(tier, STRATEGY_CONSOLE_STORAGE_SCOPE))
        localStorage.removeItem(sizeKeyFor(tier, STRATEGY_CONSOLE_STORAGE_SCOPE))
      }
    } catch {
      /* ignore：localStorage 不可用不影响状态复位 */
    }
  }
}

export function useStrategyConsole() {
  return {
    isOpen: isOpen as Readonly<Ref<boolean>>,
    targetStrategyId: targetStrategyId as Readonly<Ref<string | null>>,
    openStrategyConsole,
    closeStrategyConsole,
  }
}
