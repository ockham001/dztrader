/**
 * 策略文件工作区入口状态（#1313，契约 rest §2.14 / §4；ADR 0099）。
 *
 * 与策略控制台（composables/useStrategyConsole.ts）同一模式：入口（策略页管理员行操作
 * 「查看内容」）与宿主（App 顶层 `StrategyFileHost.vue`）分属两棵组件树，打开目标经
 * 模块级 ref 传递；单实例语义 = 打开另一策略即覆盖 `targetStrategyId`，关闭清空。
 *
 * **独立性**：本模块不读写 `useFloatingWindow` / `useOrderTicket` / 策略控制台的模块级
 * 单例；位置 / 尺寸 / 最大化记忆使用独立 storageScope `dzstrategyfiles`，按登录用户前缀
 * `dzstrategyfiles:<userId>` 落到本机 localStorage（键形如 `<scope>:<tier>` /
 * `<scope>:size:<tier>` / `<scope>:maximized:<tier>`），不跨设备同步。
 */
import { computed, ref } from 'vue'
import type { Ref } from 'vue'
import {
  maximizedKeyFor,
  positionKeyFor,
  sizeKeyFor,
  type FloatingTier,
  type Size,
} from './floatingWindow'

/** 工作区浮窗尺寸（对比策略控制台更宽，容纳左侧文件树 + 右侧多标签预览） */
export const STRATEGY_FILE_WINDOW_SIZE: Size = { width: 880, height: 640 }

/** 工作区浮窗最小尺寸（契约 rest §4 / ADR 0099：480×360） */
export const STRATEGY_FILE_MIN_SIZE: Size = { width: 480, height: 360 }

/** 工作区浮窗记忆的独立 scope（与 `dzstrategyconsole` / `dzfloating` 隔离） */
export const STRATEGY_FILE_STORAGE_SCOPE = 'dzstrategyfiles'

/**
 * 按用户隔离的 storageScope：有用户时 `dzstrategyfiles:<userId>`（本机按用户记忆），
 * 无用户（未登录 / 测试未设用户）回落 `dzstrategyfiles`。
 */
export function strategyFileStorageScope(userId?: number | string | null): string {
  const raw = userId === undefined || userId === null ? '' : String(userId).trim()
  return raw ? `${STRATEGY_FILE_STORAGE_SCOPE}:${raw}` : STRATEGY_FILE_STORAGE_SCOPE
}

/** 当前工作区目标策略 ID；null = 未打开 */
export const targetStrategyId = ref<string | null>(null)

/** 工作区是否打开（由独立目标派生，不触碰其它浮窗状态） */
export const isOpen = computed<boolean>(() => targetStrategyId.value !== null)

/** 入口：设置当前策略文件工作区目标（管理员调用；空串忽略） */
export function openStrategyFileWorkspace(id: string): void {
  if (!id) return
  targetStrategyId.value = id
}

/** 关闭：清空当前策略文件工作区目标 */
export function closeStrategyFileWorkspace(): void {
  targetStrategyId.value = null
}

/**
 * 测试专用：清空模块级单例状态与工作区位置 / 尺寸 / 最大化记忆（跨用例泄漏防护）。
 *
 * 已知五种档位键逐一删除；再遍历所有以本 scope 为前缀的键（`dzstrategyfiles:<user>:*`）
 * 一并清除，避免任意用户 ID 的残留影响后续用例。
 */
export function resetStrategyFileWorkspaceForTest(): void {
  targetStrategyId.value = null
  if (typeof localStorage === 'undefined') return
  try {
    for (const tier of ['base', 'sm', 'md', 'lg', 'xl'] as FloatingTier[]) {
      localStorage.removeItem(positionKeyFor(tier, STRATEGY_FILE_STORAGE_SCOPE))
      localStorage.removeItem(sizeKeyFor(tier, STRATEGY_FILE_STORAGE_SCOPE))
      localStorage.removeItem(maximizedKeyFor(tier, STRATEGY_FILE_STORAGE_SCOPE))
    }
    const stale: string[] = []
    for (let i = 0; i < localStorage.length; i += 1) {
      const key = localStorage.key(i)
      if (
        key
        && (key === STRATEGY_FILE_STORAGE_SCOPE || key.startsWith(`${STRATEGY_FILE_STORAGE_SCOPE}:`))
      ) {
        stale.push(key)
      }
    }
    for (const key of stale) localStorage.removeItem(key)
  } catch {
    /* ignore：localStorage 不可用不影响状态复位 */
  }
}

export function useStrategyFileWorkspace() {
  return {
    isOpen: isOpen as Readonly<Ref<boolean>>,
    targetStrategyId: targetStrategyId as Readonly<Ref<string | null>>,
    openStrategyFileWorkspace,
    closeStrategyFileWorkspace,
  }
}
