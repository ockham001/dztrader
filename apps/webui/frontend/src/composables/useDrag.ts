/**
 * 浮窗拖动（#552）：Pointer Events + **pointer capture**。
 *
 * ## 为什么不用全局 `mousemove` / `mouseup`
 *
 * 本仓既有的分隔条拖动（`DashboardView.vue` / `LogsView.vue`）是「pointerdown 时给 window
 * 挂 mousemove+mouseup」形态。那套在**快速拖动时会把指针移出窗口**：一旦指针离开浏览器
 * 窗口，window 上的 mousemove 就不再触发（不同平台/浏览器的行为不一致），浮窗卡在半路，
 * 直到用户松手才发现 mouseup 也丢了——松手位置被记成最后一次事件的位置。
 *
 * pointer capture 把后续 pointer 事件**定向**到捕获元素：即使指针移出窗口、划过 iframe、
 * 甚至拖到屏幕边缘，事件仍到达该元素，`pointerup` 一定收得到。这是 Pointer Events 规范
 * 提供的正解，也是本票明确要求的实现方式（不照抄分隔条形态）。
 *
 * ## 为什么拖拽逻辑在这里、几何在 floatingWindow.ts
 *
 * 本文件只负责**事件生命周期**（捕获、解绑、与 Vue 生命周期对齐）；夹紧/贴边/持久化
 * 是纯函数在 `floatingWindow.ts`，可独立单测。混在一起会让「快速拖动丢事件」这类缺陷
 * 只能靠真机复现。
 *
 * ## jsdom 下怎么测
 *
 * jsdom 没有 `PointerEvent` 与 `setPointerCapture`（实测 `typeof Element.prototype.setPointerCapture
 * === 'undefined'`）。因此本文件对这两个 API 做**能力检测**而非假定存在：缺失时退化为
 * 「在 window 上挂 pointermove/pointerup」——那是 jsdom 里唯一能派发合成事件的路径，
 * 也让老浏览器（无 Pointer Events）至少不崩。真实 Chrome/Edge/Safari 均走捕获分支。
 */
import { onBeforeUnmount, type Ref } from 'vue'

/** 拖动过程的回调集 */
export interface DragHandlers {
  /** 拖动开始（指针按下且已捕获）；调用方通常在这里记下起点 */
  onStart: (event: PointerEvent) => void
  /** 拖动中；参数为指针的视口坐标 */
  onMove: (pointer: { x: number; y: number }, event: PointerEvent) => void
  /** 拖动结束（松手 / 捕获丢失 / pointercancel 都走这里，保证状态一定收尾） */
  onEnd: () => void
}

/** 拖动句柄：把 `pointerdown` 绑到把手元素上 */
export interface DragController {
  /** 绑定到拖动把手的 `pointerdown` 处理器 */
  onPointerDown: (event: PointerEvent) => void
  /** 是否正在拖动（供调用方切换光标 / 抑制过渡动画） */
  isDragging: () => boolean
}

/** 元素是否支持 pointer capture（真实浏览器 true；jsdom false） */
function supportsPointerCapture(el: Element): el is Element & {
  setPointerCapture: (id: number) => void
  releasePointerCapture: (id: number) => void
} {
  return (
    typeof (el as Element & { setPointerCapture?: unknown }).setPointerCapture === 'function' &&
    typeof (el as Element & { releasePointerCapture?: unknown }).releasePointerCapture === 'function'
  )
}

/**
 * 创建拖动控制器。
 *
 * @param handlers 拖动回调
 * @param enabled 是否允许拖动（手机形态下为 false——底部面板不允许自由拖动）
 */
export function useDrag(handlers: DragHandlers, enabled: Ref<boolean>): DragController {
  let activePointerId: number | null = null
  let capturedElement: Element | null = null
  let dragging = false

  /** 无 pointer capture 时的兜底监听（只在此分支挂，正常路径不产生全局监听） */
  function attachFallbackListeners(): void {
    window.addEventListener('pointermove', handleGlobalMove)
    window.addEventListener('pointerup', handleGlobalUp)
    window.addEventListener('pointercancel', handleGlobalUp)
  }

  function detachFallbackListeners(): void {
    window.removeEventListener('pointermove', handleGlobalMove)
    window.removeEventListener('pointerup', handleGlobalUp)
    window.removeEventListener('pointercancel', handleGlobalUp)
  }

  function handleGlobalMove(event: Event): void {
    const pointer = event as PointerEvent
    if (activePointerId === null || pointer.pointerId !== activePointerId) return
    handlers.onMove({ x: pointer.clientX, y: pointer.clientY }, pointer)
  }

  function handleGlobalUp(event: Event): void {
    const pointer = event as PointerEvent
    if (activePointerId !== null && pointer.pointerId !== activePointerId) return
    finish()
  }

  /**
   * 捕获元素上的移动（正常路径：capture 生效后事件都定向到这里）。
   *
   * 参数类型是 `Event` 而非 `PointerEvent`：TS 的 `ElementEventMap` 不含 pointer 一族，
   * `el.addEventListener('pointermove', …)` 因此落到 `EventListener` 重载上。在函数内
   * 收窄比在每个调用点 `@ts-expect-error` 干净，也不影响运行期行为。
   */
  function handleCapturedMove(event: Event): void {
    const pointer = event as PointerEvent
    if (activePointerId === null || pointer.pointerId !== activePointerId) return
    handlers.onMove({ x: pointer.clientX, y: pointer.clientY }, pointer)
  }

  /** 捕获元素上的松手 / 取消 */
  function handleCapturedUp(event: Event): void {
    const pointer = event as PointerEvent
    if (activePointerId !== null && pointer.pointerId !== activePointerId) return
    finish()
  }

  function finish(): void {
    if (!dragging) return
    dragging = false
    const el = capturedElement
    const id = activePointerId
    activePointerId = null
    capturedElement = null
    if (el) {
      el.removeEventListener('pointermove', handleCapturedMove)
      el.removeEventListener('pointerup', handleCapturedUp)
      el.removeEventListener('pointercancel', handleCapturedUp)
      el.removeEventListener('lostpointercapture', handleLostCapture)
      if (id !== null && supportsPointerCapture(el)) {
        // 已经丢捕获时 release 会抛 InvalidPointerId（规范行为）；松手后无需再处理
        try {
          el.releasePointerCapture(id)
        } catch {
          /* 捕获已被浏览器释放：属于正常收尾路径，忽略 */
        }
      }
    }
    detachFallbackListeners()
    handlers.onEnd()
  }

  /** 捕获意外丢失（元素被移除 / 浏览器主动释放）时也要收尾，否则浮窗会「粘在指针上」 */
  function handleLostCapture(): void {
    finish()
  }

  function onPointerDown(event: PointerEvent): void {
    if (!enabled.value) return
    // 只响应主键（左键 / 触摸 / 手写笔主接触）；右键与中键不启动拖动
    if (event.button !== 0) return
    // 拖动把手上的按钮（关闭按钮等）不启动拖动
    const target = event.target
    if (target instanceof Element && target.closest('[data-no-drag]')) return

    // 阻止文本选择与浏览器默认拖动（图片/链接），否则拖动时整页会反蓝
    event.preventDefault()

    activePointerId = event.pointerId
    dragging = true

    const el = (event.currentTarget as Element | null) ?? null
    capturedElement = el

    handlers.onStart(event)

    if (el) {
      if (supportsPointerCapture(el)) {
        el.setPointerCapture(event.pointerId)
        // capture 生效后事件定向到 el，监听只挂在 el 上（无全局监听）
        el.addEventListener('pointermove', handleCapturedMove)
        el.addEventListener('pointerup', handleCapturedUp)
        el.addEventListener('pointercancel', handleCapturedUp)
        el.addEventListener('lostpointercapture', handleLostCapture)
      } else {
        // jsdom / 无 Pointer Events 的实现：只能退回 window 监听（见文件头）
        attachFallbackListeners()
      }
    } else {
      attachFallbackListeners()
    }
  }

  // 组件卸载时若仍在拖动（拖到一半切路由 / 关浮窗），必须收尾解绑
  onBeforeUnmount(() => {
    if (dragging) finish()
  })

  return {
    onPointerDown,
    isDragging: () => dragging,
  }
}
