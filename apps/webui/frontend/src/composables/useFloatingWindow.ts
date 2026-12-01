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
 * 见 `floatingWindow.positionKeyFor`：按**形态**（桌面浮窗 / 平板 / 手机面板）分键。
 * 不做跨设备同步（票面明确），因此只落 localStorage。
 */
import { ref, computed } from 'vue'
import {
  defaultPosition,
  formForTier,
  parseStoredPosition,
  positionKeyFor,
  serializePosition,
  type FloatingForm,
  type FloatingTier,
  type Point,
  type Size,
} from './floatingWindow'

/** 默认位置（右上角）；`resetPosition` 用它——重置必须忽略记忆位置，理由见调用点 */
export { defaultPosition }

/** localStorage 键前缀。改它会静默丢掉所有用户位置，因此只在语义变化时改。 */
export const FLOATING_WINDOW_STORAGE_PREFIX = 'dzfloating'

/** 浮窗的默认尺寸（桌面/平板形态；手机是底部面板，尺寸由 CSS 与停靠态决定） */
export const FLOATING_WINDOW_DEFAULT_SIZE: Size = { width: 420, height: 520 }

const open = ref(false)
/** 当前浮窗左上角。首次打开前为 null，由 `initialPosition()` 按视口算默认值。 */
const position = ref<Point | null>(null)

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

/** 读出某个形态的记忆位置；无记录 / 脏数据返回 null */
function readStoredPosition(form: FloatingForm): Point | null {
  if (typeof localStorage === 'undefined') return null
  try {
    return parseStoredPosition(localStorage.getItem(positionKeyFor(form, FLOATING_WINDOW_STORAGE_PREFIX)))
  } catch {
    // localStorage 被禁用（隐私模式 / 跨域策略）时不能因此打不开浮窗
    return null
  }
}

/** 写入某个形态的记忆位置（写失败静默——位置记忆是增强，不是功能前提） */
function writeStoredPosition(form: FloatingForm, point: Point): void {
  if (typeof localStorage === 'undefined') return
  try {
    localStorage.setItem(positionKeyFor(form, FLOATING_WINDOW_STORAGE_PREFIX), serializePosition(point))
  } catch {
    /* 隐私模式 / 配额满：忽略，本会话内位置仍在内存里 */
  }
}

/**
 * 首次打开时的位置：优先记忆位置，否则默认位置。
 *
 * 调用方传入当前尺寸与视口，因为「默认位置」依赖二者（右上角）；记忆位置则由
 * `clampToViewport` 在应用时兜住（窗口变小后旧位置可能越界）。
 */
export function initialPosition(form: FloatingForm, size: Size, viewport: Size): Point {
  return readStoredPosition(form) ?? defaultPosition(size, viewport)
}

/** 记住当前形态的位置（拖动结束时调用） */
export function rememberPosition(form: FloatingForm, point: Point): void {
  position.value = point
  writeStoredPosition(form, point)
}

export function useFloatingWindow() {
  /** 当前形态（由档位派生；底部面板不可自由拖动） */
  function formFor(tier: FloatingTier): FloatingForm {
    return formForTier(tier)
  }

  const isOpen = computed(() => open.value)

  return {
    isOpen,
    position,
    open: openWindow,
    close: closeWindow,
    toggle: toggleWindow,
    formFor,
    initialPosition,
    rememberPosition,
  }
}

/**
 * 强制复位模块级状态。**仅供测试 `afterEach` 使用**——单例状态跨用例泄漏会让
 * 「打开后关闭」的下一条用例一开始就看到开着的浮窗。
 */
export function resetFloatingWindowForTest(): void {
  open.value = false
  position.value = null
  if (typeof localStorage !== 'undefined') {
    try {
      for (const form of ['floating', 'edge-snapped', 'bottom-sheet'] as FloatingForm[]) {
        localStorage.removeItem(positionKeyFor(form, FLOATING_WINDOW_STORAGE_PREFIX))
      }
    } catch {
      /* ignore */
    }
  }
}
