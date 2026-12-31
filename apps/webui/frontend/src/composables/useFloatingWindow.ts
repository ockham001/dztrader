/**
 * 非模态浮窗的打开状态与位置记忆（#552）。
 *
 * ## 为什么状态在 store 而不是组件里
 *
 * 票面要求浮窗**跨路由常驻**：宿主挂在应用壳层之外（`App.vue`），路由切换只换
 * `<router-view>`，宿主不重建。既然如此，打开状态必须能被**壳层之外的任何地方**驱动
 * ——侧栏底部的常驻入口在 `Sidebar.vue` 里，它是壳层内部的组件。store 是两者唯一的交汇点，
 * 也顺带让「关闭再打开，位置还是上次的位置」成为自然结果（位置不在组件实例上）。
 *
 * ## 为什么不是 Pinia store
 *
 * 与 `useTheme` / `useScrollLock` 同形态：单实例、无服务端数据、无 devtools 需求。
 * Pinia 的 store 需要 `createPinia()` 装配，而宿主组件在 `App.vue` 之外也要能读它
 * （测试与将来的双击持仓行入口）；模块级单例没有装配前置，更省事也不会与测试的
 * `setActivePinia` 生命周期纠缠。
 *
 * ## 位置记忆的键
 *
 * 见 `floatingWindow.positionKeyFor`：按**窗口尺寸档位**（base/sm/md/lg/xl）分键，
 * 不做跨设备同步（票面明确），因此只落 localStorage。#1174 追加同口径的尺寸记忆
 * （`floatingWindow.sizeKeyFor`，键带 `:size:` 段），与位置记忆互不覆盖；#1313 再追加
 * 同口径的最大化状态记忆（`floatingWindow.maximizedKeyFor`，键带 `:maximized:` 段）。
 */
import { ref, computed } from 'vue'
import {
  defaultPosition,
  maximizedKeyFor,
  parseStoredMaximized,
  parseStoredPosition,
  parseStoredSize,
  positionKeyFor,
  serializePosition,
  serializeStoredMaximized,
  serializeStoredSize,
  sizeKeyFor,
  type FloatingTier,
  type Point,
  type Size,
} from './floatingWindow'

/** 默认位置（居中偏上）；`resetPosition` 用它——重置必须忽略记忆位置，理由见调用点 */
export { defaultPosition }

/** localStorage 键前缀。改它会静默丢掉所有用户位置，因此只在语义变化时改。 */
export const FLOATING_WINDOW_STORAGE_PREFIX = 'dzfloating'

/** 浮窗的默认尺寸（桌面/平板形态；手机是底部面板，尺寸由 CSS 与停靠态决定） */
export const FLOATING_WINDOW_DEFAULT_SIZE: Size = { width: 420, height: 520 }

const open = ref(false)

/** 打开浮窗（已打开时是 no-op，保证单实例语义） */
function openWindow(): void {
  open.value = true
}

/** 关闭浮窗（位置保留在 localStorage，下次打开恢复） */
function closeWindow(): void {
  open.value = false
}

function toggleWindow(): void {
  if (open.value) closeWindow()
  else openWindow()
}

/** 解析位置记忆前缀：空 / 纯空白回退默认前缀（调用方可传独立 scope 隔离多个浮窗） */
function storagePrefixFor(storageScope?: string): string {
  const trimmed = typeof storageScope === 'string' ? storageScope.trim() : ''
  return trimmed || FLOATING_WINDOW_STORAGE_PREFIX
}

/**
 * 读一条记忆 JSON（位置 / 尺寸共用）：localStorage 被禁用（隐私模式 / 跨域策略）或抛错时
 * 安全回落 null——记忆是增强，不能因此打不开浮窗；无记录 / 脏数据由 `parse` 判 null。
 */
function readStoredJson<T>(
  storageKey: string,
  parse: (raw: string | null) => T | null,
): T | null {
  if (typeof localStorage === 'undefined') return null
  try {
    return parse(localStorage.getItem(storageKey))
  } catch {
    return null
  }
}

/** 写一条记忆 JSON（位置 / 尺寸共用）；写失败静默（隐私模式 / 配额满：本会话内仍留在内存） */
function writeStoredJson(storageKey: string, raw: string): void {
  if (typeof localStorage === 'undefined') return
  try {
    localStorage.setItem(storageKey, raw)
  } catch {
    /* ignore */
  }
}

/** 读出某个档位的记忆位置；无记录 / 脏数据返回 null */
function readStoredPosition(tier: FloatingTier, storageScope?: string): Point | null {
  return readStoredJson(
    positionKeyFor(tier, storagePrefixFor(storageScope)),
    parseStoredPosition,
  )
}

/** 写入某个档位的记忆位置（写失败静默——位置记忆是增强，不是功能前提） */
function writeStoredPosition(tier: FloatingTier, point: Point, storageScope?: string): void {
  writeStoredJson(
    positionKeyFor(tier, storagePrefixFor(storageScope)),
    serializePosition(point),
  )
}

/** 读出某个档位的记忆尺寸；无记录 / 脏数据返回 null */
function readStoredSize(tier: FloatingTier, storageScope?: string): Size | null {
  return readStoredJson(sizeKeyFor(tier, storagePrefixFor(storageScope)), parseStoredSize)
}

/** 写入某个档位的记忆尺寸（写失败静默——尺寸记忆是增强，不是功能前提） */
function writeStoredSize(tier: FloatingTier, size: Size, storageScope?: string): void {
  writeStoredJson(
    sizeKeyFor(tier, storagePrefixFor(storageScope)),
    serializeStoredSize(size),
  )
}

/**
 * 首次打开时的位置：优先记忆位置，否则默认位置。
 *
 * 调用方传入当前尺寸与视口，因为「默认位置」依赖二者（居中偏上）；记忆位置则由
 * `clampToViewport` 在应用时兜住（窗口变小后旧位置可能越界）。
 */
export function initialPosition(
  tier: FloatingTier,
  size: Size,
  viewport: Size,
  storageScope?: string,
): Point {
  return readStoredPosition(tier, storageScope) ?? defaultPosition(size, viewport)
}

/**
 * 记住当前档位的位置（拖动结束时调用）。
 *
 * 只落 localStorage、不在模块里另存一份：浮窗的当前位置是**组件**的本地状态（拖动是逐帧的），
 * 这里再存一份必然与组件那份漂移；模块级只该持有「跨实例存活」的东西（打开状态、记忆位置）。
 */
export function rememberPosition(tier: FloatingTier, point: Point, storageScope?: string): void {
  writeStoredPosition(tier, point, storageScope)
}

/**
 * 首次打开时的尺寸偏好（#1174）：优先记忆尺寸，否则默认尺寸；**原样返回、不在这里夹紧**。
 *
 * 与 `defaultPosition` 同口径：夹紧由组件按当前视口在应用时做（`clampWindowSize`），
 * 保留用户原始意图，视口先缩小再放大时才不会被上次的夹紧值粘住。
 */
export function initialSize(
  tier: FloatingTier,
  defaultSize: Size,
  storageScope?: string,
): Size {
  return readStoredSize(tier, storageScope) ?? defaultSize
}

/**
 * 记住当前档位的尺寸（缩放结束 / 键盘微调 / 重置时调用）。
 *
 * 与 `rememberPosition` 对称：只落 localStorage，组件内的工作状态由组件自己持有。
 */
export function rememberSize(tier: FloatingTier, size: Size, storageScope?: string): void {
  writeStoredSize(tier, size, storageScope)
}

/**
 * 首次打开时的最大化状态（#1313）：优先本档位记忆，否则 false。
 *
 * 与位置 / 尺寸记忆同规则（scope + 档位独立键）；空 scope 回退默认前缀，脏值或
 * localStorage 不可用均由 `parseStoredMaximized` / `readStoredJson` 安全回落 false。
 */
export function initialMaximized(tier: FloatingTier, storageScope?: string): boolean {
  return readStoredJson(
    maximizedKeyFor(tier, storagePrefixFor(storageScope)),
    parseStoredMaximized,
  ) ?? false
}

/**
 * 记住当前档位的最大化状态（#1313 最大化 / 还原 / 重置时调用）。
 *
 * 与 `rememberPosition` / `rememberSize` 对称：只落 localStorage，按 scope + 档位隔离，
 * 不触碰位置 / 尺寸记忆键；写失败静默（记忆是增强，不是功能前提）。
 */
export function rememberMaximized(tier: FloatingTier, maximized: boolean, storageScope?: string): void {
  writeStoredJson(
    maximizedKeyFor(tier, storagePrefixFor(storageScope)),
    serializeStoredMaximized(maximized),
  )
}

export function useFloatingWindow() {
  const isOpen = computed(() => open.value)

  return {
    isOpen,
    open: openWindow,
    close: closeWindow,
    toggle: toggleWindow,
  }
}

/**
 * 强制复位模块级状态。**仅供测试 `afterEach` 使用**——单例状态跨用例泄漏会让
 * 「打开后关闭」的下一条用例一开始就看到开着的浮窗。
 */
export function resetFloatingWindowForTest(): void {
  open.value = false
  if (typeof localStorage !== 'undefined') {
    try {
      for (const tier of ['base', 'sm', 'md', 'lg', 'xl'] as FloatingTier[]) {
        localStorage.removeItem(positionKeyFor(tier, FLOATING_WINDOW_STORAGE_PREFIX))
        localStorage.removeItem(sizeKeyFor(tier, FLOATING_WINDOW_STORAGE_PREFIX))
        localStorage.removeItem(maximizedKeyFor(tier, FLOATING_WINDOW_STORAGE_PREFIX))
      }
    } catch {
      /* ignore */
    }
  }
}
