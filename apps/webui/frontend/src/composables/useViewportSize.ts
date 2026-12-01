/**
 * 视口尺寸（#552）：浮窗夹紧要读它，`useBreakpoint` 只管档位、拿不到像素。
 *
 * 为什么单独一个 composable 而不是在组件里直接 `window.innerWidth`：
 * 夹紧必须发生在**每次 resize 之后**（票面：「窗口 resize 后浮窗被夹回可见区域」），
 * 只读一次初值会让「缩小窗口」这条路径完全失效——而这恰好是缺陷最容易出现的场合。
 *
 * 用 matchMedia 吗：不行。`useBreakpoint` 的档位只能在跨档位时触发回调（浏览器不逐像素
 * 派发），而夹紧需要真实像素边界（浮窗可能在任何宽度下越界）。因此这里用 resize 事件 +
 * rAF 合并：拖动窗口时 resize 可达数百次/秒，直接每次 setState 会痛打 Vue 的调度器。
 */
import { onScopeDispose, ref, type Ref } from 'vue'

export interface ViewportSize {
  width: number
  height: number
}

/** 读取当前视口尺寸（测试可 stub `window.innerWidth/innerHeight`） */
export function readViewport(): ViewportSize {
  return {
    width: typeof window === 'undefined' ? 0 : window.innerWidth,
    height: typeof window === 'undefined' ? 0 : window.innerHeight,
  }
}

/**
 * 响应式视口尺寸。
 *
 * 必须在 Vue 的 effect scope 内调用（组件 `setup` 或 `effectScope`），否则监听器不会
 * 随作用域销毁——测试里会跨用例泄漏。
 */
export function useViewportSize(): Ref<ViewportSize> {
  const size = ref<ViewportSize>(readViewport())

  let frame = 0

  function sync(): void {
    const next = readViewport()
    // 只在真的变化时写：resize 里大量重复尺寸会白白触发依赖更新
    if (next.width !== size.value.width || next.height !== size.value.height) {
      size.value = next
    }
  }

  function onResize(): void {
    // 合并同一帧内的多次 resize（拖动窗口大小的典型形态）
    if (typeof window.requestAnimationFrame === 'function') {
      if (frame !== 0) return
      frame = window.requestAnimationFrame(() => {
        frame = 0
        sync()
      })
      return
    }
    sync()
  }

  if (typeof window !== 'undefined') {
    window.addEventListener('resize', onResize)
  }

  onScopeDispose(() => {
    if (typeof window !== 'undefined') {
      window.removeEventListener('resize', onResize)
    }
    if (frame !== 0 && typeof window.cancelAnimationFrame === 'function') {
      window.cancelAnimationFrame(frame)
      frame = 0
    }
  })

  return size
}
