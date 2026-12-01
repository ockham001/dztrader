import { describe, it, expect, afterEach } from 'vitest'
import {
  overlayStackDepth,
  registerOverlay,
  resetOverlayStackForTest,
} from '../overlayStack'

// 浮层**关闭顺序**（#552）。这是「Esc 只关最上层」的判定源，模态与浮窗共用。
// 断言的是注册顺序语义，不挂组件——组件层的 Esc 通路另有 FloatingWindow.spec 覆盖。

afterEach(() => {
  resetOverlayStackForTest()
})

describe('overlayStack 注册顺序', () => {
  it('空栈深度为 0', () => {
    expect(overlayStackDepth()).toBe(0)
  })

  it('后注册者为最上层（Esc 先关它）', () => {
    const first = registerOverlay()
    const second = registerOverlay()
    expect(first.isTopmost()).toBe(false)
    expect(second.isTopmost()).toBe(true)
  })

  it('唯一一层时它自己就是最上层', () => {
    const only = registerOverlay()
    expect(only.isTopmost()).toBe(true)
  })

  it('上层出栈后，下层重新成为最上层', () => {
    const lower = registerOverlay()
    const upper = registerOverlay()
    upper.unregister()
    expect(lower.isTopmost()).toBe(true)
    expect(overlayStackDepth()).toBe(1)
  })

  it('重复 unregister 安全（不抛、不误删别的层）', () => {
    const lower = registerOverlay()
    const upper = registerOverlay()
    upper.unregister()
    upper.unregister()
    expect(lower.isTopmost()).toBe(true)
    expect(overlayStackDepth()).toBe(1)
  })

  it('出栈不改变其余层的相对顺序（中间层出栈后栈顶仍是最后注册的）', () => {
    const a = registerOverlay()
    const b = registerOverlay()
    const c = registerOverlay()
    b.unregister()
    expect(a.isTopmost()).toBe(false)
    expect(c.isTopmost()).toBe(true)
    expect(overlayStackDepth()).toBe(2)
  })

  it('顺序是会话顺序而非层级：先注册的低层不会因为它「视觉更高」而变成最上层', () => {
    // 这是本文件存在的理由。浮窗（z-index 600）先打开、业务模态（1000）后打开：
    // 模态在最上层；模态关闭后回到浮窗——按 z-index 排序会得到相反结论。
    const floating = registerOverlay()
    const modal = registerOverlay()
    expect(modal.isTopmost()).toBe(true)
    expect(floating.isTopmost()).toBe(false)

    modal.unregister()
    expect(floating.isTopmost()).toBe(true)
  })
})
