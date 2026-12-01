import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { mount, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import FloatingWindow from '../FloatingWindow.vue'
import Modal from '../Modal.vue'
import { overlayStackDepth, resetOverlayStackForTest } from '@/composables/overlayStack'
import { resetFloatingWindowForTest } from '@/composables/useFloatingWindow'

// 非模态浮窗组件（#552）：三端形态、拖动（pointer capture）、Esc 顶层语义、非模态三定义。
//
// jsdom 没有 PointerEvent / setPointerCapture（实测），因此：
//   - 事件用 `PointerEvent` 的 polyfill 桩（构造 MouseEvent 后补 pointerId/button/clientX/Y），
//     这是唯一能在 jsdom 里驱动 pointerdown/pointermove/pointerup 的方式；
//   - useDrag 对 setPointerCapture 做能力检测并退回 window 监听（实现里有这条路径），
//     所以这里同时验证「有 capture」与「无 capture」两种分支——真实浏览器走前者。

let mockWidth = 1280
let mockHeight = 800
const listeners = new Set<() => void>()

const stubs = {
  Icon: { props: ['name', 'size'], template: '<span class="icon" :data-icon="name" />' },
}

beforeEach(() => {
  mockWidth = 1280
  mockHeight = 800
  listeners.clear()
  vi.stubGlobal('matchMedia', (q: string) => ({
    media: q,
    get matches(): boolean {
      const m = q.match(/\(min-width:\s*([\d.]+)px\)/)
      return m ? mockWidth >= Number.parseFloat(m[1]) : false
    },
    addEventListener: (_t: string, cb: () => void) => listeners.add(cb),
    removeEventListener: (_t: string, cb: () => void) => listeners.delete(cb),
  }))
  // jsdom 的 innerWidth/innerHeight 可写（configurable）
  Object.defineProperty(window, 'innerWidth', { value: mockWidth, configurable: true, writable: true })
  Object.defineProperty(window, 'innerHeight', { value: mockHeight, configurable: true, writable: true })
  // rAF 在 jsdom 存在；测试里直接同步执行，避免夹紧断言要等帧
  vi.stubGlobal('requestAnimationFrame', (cb: FrameRequestCallback) => {
    cb(0)
    return 1
  })
  vi.stubGlobal('cancelAnimationFrame', () => {})
})

afterEach(() => {
  vi.unstubAllGlobals()
  resetOverlayStackForTest()
  resetFloatingWindowForTest()
  document.body.innerHTML = ''
})

function setViewport(width: number, height = 800): void {
  mockWidth = width
  mockHeight = height
  Object.defineProperty(window, 'innerWidth', { value: width, configurable: true, writable: true })
  Object.defineProperty(window, 'innerHeight', { value: height, configurable: true, writable: true })
  for (const cb of listeners) cb()
  window.dispatchEvent(new Event('resize'))
}

function mountWindow(open = true) {
  return mount(FloatingWindow, {
    props: { open, title: '浮窗' },
    slots: { default: '<div class="slot-content">内容</div>' },
    global: { stubs },
    attachTo: document.body,
  })
}

/** 派发 pointer 事件（jsdom 无 PointerEvent，用 MouseEvent 补字段） */
function pointer(target: EventTarget, type: string, init: {
  pointerId?: number
  clientX?: number
  clientY?: number
  button?: number
}): void {
  const event = new MouseEvent(type, {
    bubbles: true,
    cancelable: true,
    clientX: init.clientX ?? 0,
    clientY: init.clientY ?? 0,
    button: init.button ?? 0,
  })
  Object.defineProperty(event, 'pointerId', { value: init.pointerId ?? 1 })
  target.dispatchEvent(event)
}

function pane(wrapper: VueWrapper): HTMLElement {
  const el = document.querySelector<HTMLElement>('[data-test="floating-window"]')
  expect(el, '浮窗未渲染').not.toBeNull()
  void wrapper
  return el!
}

let wrapper: VueWrapper | null = null

afterEach(() => {
  wrapper?.unmount()
  wrapper = null
})

describe('FloatingWindow 非模态语义（#552 AC：无遮罩 / 不锁滚动 / 不抢焦点）', () => {
  it('role=dialog 且**不带** aria-modal（非模态的定义）', async () => {
    wrapper = mountWindow()
    await nextTick()
    const dialog = pane(wrapper)
    expect(dialog.getAttribute('role')).toBe('dialog')
    // 关键断言：非模态不得声明 aria-modal="true"
    expect(dialog.getAttribute('aria-modal')).not.toBe('true')
  })

  it('有可访问名（role=dialog 必须有名字，否则读屏只报「对话区」）', async () => {
    wrapper = mountWindow()
    await nextTick()
    expect(pane(wrapper).getAttribute('aria-label')).toBe('浮窗')
  })

  it('不渲染任何遮罩层（背后页面照常可见可点）', async () => {
    wrapper = mountWindow()
    await nextTick()
    expect(document.querySelector('.modal-overlay')).toBeNull()
    // 浮窗内也不得有全屏覆盖元素
    expect(pane(wrapper).querySelector('.modal-overlay')).toBeNull()
  })

  it('不锁定 body 滚动（模态才锁）', async () => {
    wrapper = mountWindow()
    await nextTick()
    expect(document.body.style.overflow).not.toBe('hidden')
  })

  it('打开时不抢焦点：activeElement 不变', async () => {
    const trigger = document.createElement('button')
    document.body.appendChild(trigger)
    trigger.focus()
    expect(document.activeElement).toBe(trigger)

    wrapper = mountWindow(false)
    await wrapper.setProps({ open: true })
    await nextTick()
    await nextTick()

    // 与 Modal.spec 的「打开时把焦点移入对话框」正好相反——这是非模态的定义
    expect(document.activeElement).toBe(trigger)
  })

  it('打开时 body 上的滚动锁计数不受影响（不与 useScrollLock 交互）', async () => {
    wrapper = mountWindow(false)
    const before = document.body.style.overflow
    await wrapper.setProps({ open: true })
    await nextTick()
    expect(document.body.style.overflow).toBe(before)
  })
})

describe('FloatingWindow 三端形态（#552 AC）', () => {
  it('桌面（≥1024）→ floating 形态', async () => {
    setViewport(1280)
    wrapper = mountWindow()
    await nextTick()
    expect(pane(wrapper).classList.contains('ds-floating-window--floating')).toBe(true)
    // 桌面形态下没有底部面板的拖动条
    expect(document.querySelector('[data-test="floating-window-grip"]')).toBeNull()
  })

  it('平板（768–1023）→ edge-snapped 形态', async () => {
    setViewport(900)
    wrapper = mountWindow()
    await nextTick()
    expect(pane(wrapper).classList.contains('ds-floating-window--edge-snapped')).toBe(true)
  })

  it('窄屏（<768）→ bottom-sheet 形态，且渲染上拉/下滑拖动条', async () => {
    setViewport(600)
    wrapper = mountWindow()
    await nextTick()
    expect(pane(wrapper).classList.contains('ds-floating-window--bottom-sheet')).toBe(true)
    expect(document.querySelector('[data-test="floating-window-grip"]')).not.toBeNull()
  })

  it('跨断点切换形态时随之变形（不是只在挂载时判一次）', async () => {
    setViewport(1280)
    wrapper = mountWindow()
    await nextTick()
    expect(pane(wrapper).classList.contains('ds-floating-window--floating')).toBe(true)

    setViewport(600)
    await nextTick()
    expect(pane(wrapper).classList.contains('ds-floating-window--bottom-sheet')).toBe(true)
  })

  it('窄屏形态下不渲染自由拖动的把手语义（不可自由拖动）', async () => {
    setViewport(600)
    wrapper = mountWindow()
    await nextTick()
    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')
    expect(handle).not.toBeNull()
    expect(handle!.classList.contains('is-draggable')).toBe(false)
  })
})

describe('FloatingWindow 拖动（#552 AC：pointer capture，快速拖动不丢事件）', () => {
  it('拖动标题栏改变位置（pointerdown → pointermove）', async () => {
    wrapper = mountWindow()
    await nextTick()
    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!
    const before = pane(wrapper).style.left

    pointer(handle, 'pointerdown', { pointerId: 7, clientX: 1000, clientY: 100 })
    pointer(handle, 'pointermove', { pointerId: 7, clientX: 900, clientY: 160 })
    await nextTick()

    expect(pane(wrapper).style.left).not.toBe(before)
  })

  it('**没有 pointer capture 时**也收得到移动（jsdom 兜底分支）', async () => {
    // jsdom 无 setPointerCapture：实现应退回 window 监听，事件照常到达。
    // 这条用例同时证明「不依赖 capture 才能工作」这一层没有被写坏。
    wrapper = mountWindow()
    await nextTick()
    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!
    const before = pane(wrapper).style.left

    pointer(handle, 'pointerdown', { pointerId: 3, clientX: 500, clientY: 50 })
    pointer(window, 'pointermove', { pointerId: 3, clientX: 560, clientY: 90 })
    await nextTick()

    expect(pane(wrapper).style.left).not.toBe(before)
    pointer(window, 'pointerup', { pointerId: 3 })
  })

  it('**有 pointer capture 时**把 move/up 定向到捕获元素（真实浏览器路径）', async () => {
    const captured: string[] = []
    // 给 Element 原型装上 capture 能力（模拟真实浏览器）
    const proto = Element.prototype as unknown as {
      setPointerCapture?: (id: number) => void
      releasePointerCapture?: (id: number) => void
    }
    const setSpy = vi.fn((id: number) => { captured.push(`set:${id}`) })
    const releaseSpy = vi.fn((id: number) => { captured.push(`release:${id}`) })
    proto.setPointerCapture = setSpy
    proto.releasePointerCapture = releaseSpy

    try {
      wrapper = mountWindow()
      await nextTick()
      const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!
      const before = pane(wrapper).style.left

      pointer(handle, 'pointerdown', { pointerId: 11, clientX: 400, clientY: 40 })
      // capture 生效：事件派发到 handle 本身（浏览器把事件定向给它）
      pointer(handle, 'pointermove', { pointerId: 11, clientX: 460, clientY: 80 })
      await nextTick()

      expect(setSpy).toHaveBeenCalledWith(11)
      expect(pane(wrapper).style.left).not.toBe(before)

      pointer(handle, 'pointerup', { pointerId: 11 })
      expect(releaseSpy).toHaveBeenCalledWith(11)
    } finally {
      delete (proto as { setPointerCapture?: unknown }).setPointerCapture
      delete (proto as { releasePointerCapture?: unknown }).releasePointerCapture
    }
  })

  it('松手后不再跟随指针（pointerup 解绑）', async () => {
    wrapper = mountWindow()
    await nextTick()
    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!

    pointer(handle, 'pointerdown', { pointerId: 5, clientX: 600, clientY: 100 })
    pointer(handle, 'pointermove', { pointerId: 5, clientX: 620, clientY: 120 })
    await nextTick()
    pointer(window, 'pointerup', { pointerId: 5 })
    await nextTick()

    const afterUp = pane(wrapper).style.left
    pointer(window, 'pointermove', { pointerId: 5, clientX: 200, clientY: 400 })
    await nextTick()
    expect(pane(wrapper).style.left).toBe(afterUp)
  })

  it('右键不启动拖动（button !== 0）', async () => {
    wrapper = mountWindow()
    await nextTick()
    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!
    const before = pane(wrapper).style.left

    pointer(handle, 'pointerdown', { pointerId: 9, clientX: 500, clientY: 100, button: 2 })
    pointer(window, 'pointermove', { pointerId: 9, clientX: 700, clientY: 300 })
    await nextTick()

    expect(pane(wrapper).style.left).toBe(before)
  })

  it('拖动时夹紧在视口内（不会把标题栏拖出视口）', async () => {
    wrapper = mountWindow()
    await nextTick()
    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!

    // 往上狠狠拖：y 不得为负（标题栏是唯一把手）
    pointer(handle, 'pointerdown', { pointerId: 13, clientX: 800, clientY: 200 })
    pointer(window, 'pointermove', { pointerId: 13, clientX: 800, clientY: -5000 })
    await nextTick()

    const top = parseFloat(pane(wrapper).style.top || '0')
    expect(top).toBeGreaterThanOrEqual(0)
    pointer(window, 'pointerup', { pointerId: 13 })
  })

  it('关闭按钮上的 pointerdown 不启动拖动（data-no-drag）', async () => {
    wrapper = mountWindow()
    await nextTick()
    const close = document.querySelector<HTMLElement>('[data-test="floating-window-close"]')!
    const before = pane(wrapper).style.left

    pointer(close, 'pointerdown', { pointerId: 15, clientX: 600, clientY: 100 })
    pointer(window, 'pointermove', { pointerId: 15, clientX: 900, clientY: 300 })
    await nextTick()

    expect(pane(wrapper).style.left).toBe(before)
  })
})

describe('FloatingWindow 键盘可达（#552：键盘用户不被只能鼠标拖动的窗口困住）', () => {
  it('把手上方向键微调位置', async () => {
    wrapper = mountWindow()
    await nextTick()
    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!
    const beforeLeft = parseFloat(pane(wrapper).style.left || '0')

    handle.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowLeft', bubbles: true }))
    await nextTick()

    expect(parseFloat(pane(wrapper).style.left || '0')).toBe(beforeLeft - 10)
  })

  it('提供「重置位置」的可发现入口（可访问名）', async () => {
    wrapper = mountWindow()
    await nextTick()
    const reset = document.querySelector<HTMLElement>('[data-test="floating-window-reset"]')
    expect(reset).not.toBeNull()
    expect(reset!.getAttribute('aria-label')).toBe('重置浮窗位置')
  })

  it('重置位置把浮窗移回默认位置', async () => {
    wrapper = mountWindow()
    await nextTick()
    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!

    pointer(handle, 'pointerdown', { pointerId: 21, clientX: 700, clientY: 100 })
    pointer(window, 'pointermove', { pointerId: 21, clientX: 100, clientY: 60 })
    pointer(window, 'pointerup', { pointerId: 21 })
    await nextTick()
    const movedLeft = pane(wrapper).style.left

    document.querySelector<HTMLElement>('[data-test="floating-window-reset"]')!.click()
    await nextTick()
    expect(pane(wrapper).style.left).not.toBe(movedLeft)
  })
})

describe('FloatingWindow Esc 顶层语义（#552 AC：与业务模态共存时只关最上层）', () => {
  function mountBoth() {
    wrapper = mount(FloatingWindow, {
      props: { open: true, title: '浮窗' },
      slots: { default: '<div>内容</div>' },
      global: { stubs },
      attachTo: document.body,
    })
    return mount(Modal, {
      props: { open: true, title: '业务对话框' },
      slots: { default: '<button type="button">动作</button>' },
      global: { stubs },
      attachTo: document.body,
    })
  }

  function pressEsc(): void {
    document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true }))
  }

  it('浮窗先开、模态后开：按 Esc 只关模态，浮窗仍在', async () => {
    const modal = mountBoth()
    await nextTick()
    await nextTick()

    pressEsc()
    await nextTick()

    expect(modal.emitted('close')).toHaveLength(1)
    expect(wrapper!.emitted('close')).toBeUndefined()
  })

  it('模态关闭后，Esc 才轮到浮窗', async () => {
    const modal = mountBoth()
    await nextTick()
    await nextTick()

    pressEsc()
    await nextTick()
    expect(wrapper!.emitted('close')).toBeUndefined()

    await modal.setProps({ open: false })
    await nextTick()
    await nextTick()

    pressEsc()
    await nextTick()
    expect(wrapper!.emitted('close')).toHaveLength(1)
    modal.unmount()
  })

  it('只有浮窗时，Esc 关闭它', async () => {
    wrapper = mountWindow()
    await nextTick()
    pressEsc()
    await nextTick()
    expect(wrapper.emitted('close')).toHaveLength(1)
  })

  it('浮窗关闭状态不响应 Esc（不产生幽灵关闭）', async () => {
    wrapper = mountWindow(false)
    await nextTick()
    pressEsc()
    await nextTick()
    expect(wrapper.emitted('close')).toBeUndefined()
  })

  it('关闭后从关闭顺序登记表出栈（不留死令牌压制下层）', async () => {
    wrapper = mountWindow()
    await nextTick()
    expect(overlayStackDepth()).toBe(1)

    await wrapper.setProps({ open: false })
    await nextTick()
    expect(overlayStackDepth()).toBe(0)
  })

  it('卸载时也出栈（拖到一半切路由也不能留下死令牌）', async () => {
    wrapper = mountWindow()
    await nextTick()
    expect(overlayStackDepth()).toBe(1)

    wrapper.unmount()
    wrapper = null
    expect(overlayStackDepth()).toBe(0)
  })
})

describe('FloatingWindow 底部面板（#552 AC：可上拉全屏、下滑关闭、不可自由拖动）', () => {
  function grip(): HTMLElement {
    const el = document.querySelector<HTMLElement>('[data-test="floating-window-grip"]')
    expect(el, '窄屏应渲染上拉/下滑拖动条').not.toBeNull()
    return el!
  }

  it('上拉超过中点 → 展开到接近全屏', async () => {
    setViewport(600, 900)
    wrapper = mountWindow()
    await nextTick()

    const g = grip()
    const before = parseFloat(pane(wrapper).style.height || '0')
    // 从收起态向上拖足够远（超过两态高度差的一半）
    pointer(g, 'pointerdown', { pointerId: 51, clientX: 300, clientY: 800 })
    pointer(window, 'pointermove', { pointerId: 51, clientX: 300, clientY: 100 })
    pointer(window, 'pointerup', { pointerId: 51 })
    await nextTick()

    expect(parseFloat(pane(wrapper).style.height || '0')).toBeGreaterThan(before)
  })

  it('收起态继续下滑超过阈值 → 关闭面板', async () => {
    setViewport(600, 900)
    wrapper = mountWindow()
    await nextTick()
    expect(wrapper.emitted('close')).toBeUndefined()

    const g = grip()
    // 已处于收起态，继续往下拖很远
    pointer(g, 'pointerdown', { pointerId: 53, clientX: 300, clientY: 400 })
    pointer(window, 'pointermove', { pointerId: 53, clientX: 300, clientY: 880 })
    pointer(window, 'pointerup', { pointerId: 53 })
    await nextTick()

    expect(wrapper.emitted('close')).toHaveLength(1)
  })

  it('小幅下滑不关闭（只是保持收起）——避免误关丢掉正在填的内容', async () => {
    setViewport(600, 900)
    wrapper = mountWindow()
    await nextTick()
    const g = grip()

    pointer(g, 'pointerdown', { pointerId: 55, clientX: 300, clientY: 400 })
    pointer(window, 'pointermove', { pointerId: 55, clientX: 300, clientY: 430 })
    pointer(window, 'pointerup', { pointerId: 55 })
    await nextTick()

    expect(wrapper.emitted('close')).toBeUndefined()
  })

  it('面板形态下拖动标题栏不改变位置（不可自由拖动）', async () => {
    setViewport(600, 900)
    wrapper = mountWindow()
    await nextTick()
    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!
    const beforeLeft = pane(wrapper).style.left
    const beforeTop = pane(wrapper).style.top

    pointer(handle, 'pointerdown', { pointerId: 57, clientX: 300, clientY: 300 })
    pointer(window, 'pointermove', { pointerId: 57, clientX: 100, clientY: 600 })
    await nextTick()

    expect(pane(wrapper).style.left).toBe(beforeLeft)
    expect(pane(wrapper).style.top).toBe(beforeTop)
  })
})

describe('FloatingWindow 位置记忆（#552 AC：关闭再打开，位置恢复）', () => {
  it('拖动后关闭再打开，位置恢复', async () => {
    wrapper = mountWindow()
    await nextTick()
    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!

    pointer(handle, 'pointerdown', { pointerId: 31, clientX: 800, clientY: 200 })
    pointer(window, 'pointermove', { pointerId: 31, clientX: 700, clientY: 260 })
    pointer(window, 'pointerup', { pointerId: 31 })
    await nextTick()
    const saved = pane(wrapper).style.left

    await wrapper.setProps({ open: false })
    await nextTick()
    await wrapper.setProps({ open: true })
    await nextTick()

    expect(pane(wrapper).style.left).toBe(saved)
  })

  it('窗口缩小后重新打开，位置被夹回可见区域（不会消失）', async () => {
    // 先在宽屏把浮窗拖到右侧
    setViewport(1600, 900)
    wrapper = mountWindow()
    await nextTick()
    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!
    pointer(handle, 'pointerdown', { pointerId: 41, clientX: 900, clientY: 200 })
    pointer(window, 'pointermove', { pointerId: 41, clientX: 1500, clientY: 200 })
    pointer(window, 'pointerup', { pointerId: 41 })
    await nextTick()

    // 缩到很小的窗口：位置必须被夹回，left 不能超过新视口宽
    setViewport(500, 700)
    await nextTick()
    await nextTick()

    const left = parseFloat(pane(wrapper).style.left || '0')
    expect(left).toBeLessThan(500)
  })
})
