import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest'
import { readFileSync } from 'node:fs'
import { dirname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import { mount, type VueWrapper } from '@vue/test-utils'
import { nextTick } from 'vue'
import FloatingWindow from '../FloatingWindow.vue'
import Modal from '../Modal.vue'
import { overlayStackDepth, resetOverlayStackForTest } from '@/composables/overlayStack'
import { createMediaBlock, createStyleRuleBody } from '@/components/trading/__tests__/styleRuleBody'
import { resetFloatingWindowForTest } from '@/composables/useFloatingWindow'
import {
  defaultPosition,
  maximizedKeyFor,
  parseStoredSize,
  positionKeyFor,
  sizeKeyFor,
} from '@/composables/floatingWindow'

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
    // 字面要求：属性必须**不存在**。断言 `!== 'true'` 区分不出「缺失 / ="false" / ="no"」
    // 三种实现，等于没守（审查实测：删掉整行照样全绿）。
    expect(dialog.hasAttribute('aria-modal')).toBe(false)
    expect(dialog.getAttribute('aria-modal')).toBeNull()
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

  it('关闭时焦点在浮窗内 → 焦点归还给进入前的触发元素（#552 AC）', async () => {
    // 非模态不抢焦点，但用户可以**主动点进**浮窗。此时若直接卸载，焦点会掉到 body
    // （键盘用户被抛回文档开头）。这条断言在修复前是红的。
    const trigger = document.createElement('button')
    trigger.textContent = '打开浮窗'
    document.body.appendChild(trigger)
    trigger.focus()

    wrapper = mountWindow()
    await nextTick()

    // 用户把焦点移进浮窗（点关闭按钮）
    const closeBtn = document.querySelector<HTMLElement>('[data-test="floating-window-close"]')!
    closeBtn.focus()
    expect(document.activeElement).toBe(closeBtn)

    closeBtn.click()
    await nextTick()
    // 组件只 emit，真正卸载由父组件把 open 置 false
    await wrapper.setProps({ open: false })
    await nextTick()

    expect(document.activeElement).toBe(trigger)
    trigger.remove()
  })

  it('关闭时焦点不在浮窗内 → 不动焦点（不抢用户的当前位置）', async () => {
    const elsewhere = document.createElement('input')
    document.body.appendChild(elsewhere)
    elsewhere.focus()

    wrapper = mountWindow()
    await nextTick()
    await wrapper.setProps({ open: false })
    await nextTick()

    expect(document.activeElement).toBe(elsewhere)
    elsewhere.remove()
  })

  it('曾进入浮窗、但关闭前焦点已移出 → 不把焦点抢回进入前的元素', async () => {
    // 这条才咬得住 `focusIsInside` 守卫：`focusBeforeEntry` 此时**非 null**（用户确实进过浮窗），
    // 若去掉「焦点仍在浮窗内」这个前置判断，焦点会被无条件抢回 trigger。
    // 上一条用例在该场景下 focusBeforeEntry 为 null，删掉守卫也照样绿（审查实测）。
    const trigger = document.createElement('button')
    document.body.appendChild(trigger)
    trigger.focus()

    wrapper = mountWindow()
    await nextTick()

    // 用户进入浮窗 → 又用别的途径把焦点移到外部另一个控件
    document.querySelector<HTMLElement>('[data-test="floating-window-close"]')!.focus()
    await nextTick()
    const elsewhere = document.createElement('input')
    document.body.appendChild(elsewhere)
    elsewhere.focus()

    await wrapper.setProps({ open: false })
    await nextTick()

    // 焦点必须留在用户当前所在的 elsewhere，不能被「归还」逻辑抢回 trigger
    expect(document.activeElement).toBe(elsewhere)
    trigger.remove()
    elsewhere.remove()
  })

  it('进入前的元素已从 DOM 移除 → 关闭时不抛异常、也不指回脱离文档的元素', async () => {
    const trigger = document.createElement('button')
    document.body.appendChild(trigger)
    trigger.focus()

    wrapper = mountWindow()
    await nextTick()
    document.querySelector<HTMLElement>('[data-test="floating-window-close"]')!.focus()
    await nextTick()

    trigger.remove() // 触发元素被销毁（如它所在的页面区被换掉）
    await wrapper.setProps({ open: false })
    await nextTick()

    expect(document.activeElement).not.toBe(trigger)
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
  it('拖动把手真实可聚焦（裸 div 不可聚焦 → 方向键在浏览器里收不到）', async () => {
    wrapper = mountWindow()
    await nextTick()
    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!
    // tabindex 不是可选的修饰：没有它 keydown 只能从内部按钮冒泡上来，
    // 「按方向键移动浮窗」对纯键盘用户不可达（审查实测删掉该绑定全绿 = 无守点）。
    expect(handle.getAttribute('tabindex')).toBe('0')
    handle.focus()
    expect(document.activeElement).toBe(handle)
  })

  it('底部面板形态下把手不可聚焦（不可自由拖动时不该进 Tab 序列）', async () => {
    setViewport(600)
    wrapper = mountWindow()
    await nextTick()
    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!
    expect(handle.hasAttribute('tabindex')).toBe(false)
    handle.focus()
    expect(document.activeElement).not.toBe(handle)
  })

  it('把手上方向键微调位置（焦点在把手上）', async () => {
    wrapper = mountWindow()
    await nextTick()
    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!
    const beforeLeft = parseFloat(pane(wrapper).style.left || '0')

    // 先真的聚焦，再派发——模拟键盘用户的真实路径
    handle.focus()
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

  it('模态先开、浮窗后开：按 Esc 只关浮窗，模态仍在（会话顺序，不是层级顺序）', async () => {
    // 这是「关闭顺序 ≠ 层级顺序」的关键分叉点：浮窗 z-index 600 < 模态 1000，
    // 但它是**后打开**的，所以应当先被 Esc 关掉。
    // 若 isTopmost 退回按 Tab 栈判定（#552 之前的实现），浮窗永远不会是最上层，
    // 这条用例会红——它守住了本次对 useFocusTrap 的语义改写。
    const modal = mount(Modal, {
      props: { open: true, title: '业务对话框' },
      slots: { default: '<button type="button">动作</button>' },
      global: { stubs },
      attachTo: document.body,
    })
    wrapper = mount(FloatingWindow, {
      props: { open: true, title: '浮窗' },
      slots: { default: '<div>内容</div>' },
      global: { stubs },
      attachTo: document.body,
    })
    await nextTick()
    await nextTick()

    pressEsc()
    await nextTick()

    expect(wrapper.emitted('close')).toHaveLength(1)
    expect(modal.emitted('close')).toBeUndefined()
    modal.unmount()
  })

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

  it('窗口缩小后位置被夹回可见区域（不会消失）', async () => {
    // 先在宽屏把浮窗拖到右侧极限
    setViewport(1600, 900)
    wrapper = mountWindow()
    await nextTick()
    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!
    pointer(handle, 'pointerdown', { pointerId: 41, clientX: 900, clientY: 200 })
    pointer(window, 'pointermove', { pointerId: 41, clientX: 1500, clientY: 200 })
    pointer(window, 'pointerup', { pointerId: 41 })
    await nextTick()

    // 关键：缩到 1100 而不是 500——1100 仍是 lg 档（≥1024），形态仍是**自由浮窗**，
    // 因此 `paneStyle` 依然产出 `left`，夹紧才有可观测的量。
    // 缩到 <768 会切到 bottom-sheet、`left` 根本不再输出，断言会退化成 `0 < 500` 恒真
    // （审查实测：删掉整段 resize 重夹逻辑，那种写法照样全绿）。
    const beforeShrink = parseFloat(pane(wrapper).style.left || '0')
    expect(beforeShrink).toBeGreaterThan(1100 - 48) // 确实在旧视口的右侧外面

    setViewport(1100, 900)
    await nextTick()
    await nextTick()

    const left = parseFloat(pane(wrapper).style.left || '0')
    // 至少 MIN_VISIBLE_EDGE 宽留在新视口内
    expect(left).toBeLessThanOrEqual(1100 - 48)
    expect(left + 420).toBeGreaterThan(0)
  })

  it('跨断点换形态后位置也被重新收敛（与上一条同一段逻辑、不同分支）', async () => {
    // 桌面拖到右下 → 切到 md（贴边吸附）：x 必须变成「贴右边缘」而不是停在旧坐标
    setViewport(1280, 900)
    wrapper = mountWindow()
    await nextTick()
    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!
    pointer(handle, 'pointerdown', { pointerId: 43, clientX: 700, clientY: 100 })
    pointer(window, 'pointermove', { pointerId: 43, clientX: 900, clientY: 400 })
    pointer(window, 'pointerup', { pointerId: 43 })
    await nextTick()

    setViewport(900, 900)
    await nextTick()
    await nextTick()

    const left = parseFloat(pane(wrapper).style.left || '0')
    // 900 宽下贴右吸附：900 - 420 - 8 = 472
    expect(left).toBe(900 - 420 - 8)
  })
})

describe('FloatingWindow 位置记忆 scope 隔离（#1010）', () => {
  const SCOPED = 'dzstrategyconsole'
  const ALL_TIERS = ['base', 'sm', 'md', 'lg', 'xl'] as const

  beforeEach(() => {
    localStorage.clear()
  })

  afterEach(() => {
    for (const tier of ALL_TIERS) {
      localStorage.removeItem(positionKeyFor(tier, SCOPED))
    }
  })

  function mountScoped(storageScope?: string): VueWrapper {
    return mount(FloatingWindow, {
      props: storageScope === undefined
        ? { open: true, title: '浮窗' }
        : { open: true, title: '浮窗', storageScope },
      slots: { default: '<div class="slot-content">内容</div>' },
      global: { stubs },
      attachTo: document.body,
    })
  }

  it('storageScope 位置写入独立键，不与默认 dzfloating 互相覆盖', async () => {
    // 控制台浮窗：拖到新位置，只写 dzstrategyconsole:<tier>
    const scoped = mountScoped(SCOPED)
    await nextTick()
    const scopedHandle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!
    pointer(scopedHandle, 'pointerdown', { pointerId: 61, clientX: 800, clientY: 200 })
    pointer(window, 'pointermove', { pointerId: 61, clientX: 650, clientY: 260 })
    pointer(window, 'pointerup', { pointerId: 61 })
    await nextTick()

    const scopedLeft = pane(scoped).style.left
    const scopedTop = pane(scoped).style.top
    const defaultPoint = defaultPosition({ width: 420, height: 520 }, { width: 1280, height: 800 })
    expect(parseFloat(scopedLeft)).not.toBeCloseTo(defaultPoint.x)
    expect(localStorage.getItem(positionKeyFor('xl', SCOPED))).not.toBeNull()
    expect(localStorage.getItem(positionKeyFor('xl', 'dzfloating'))).toBeNull()
    scoped.unmount()

    // 默认浮窗（下单板）：读不到控制台 scope 的记忆，仍落在默认位置
    const plain = mountScoped()
    await nextTick()
    expect(parseFloat(pane(plain).style.left)).toBeCloseTo(defaultPoint.x)
    expect(parseFloat(pane(plain).style.top)).toBeCloseTo(defaultPoint.y)

    // 默认浮窗拖动写入 dzfloating，不改写控制台 scope 的记录
    const scopedRawBefore = localStorage.getItem(positionKeyFor('xl', SCOPED))
    const plainHandle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!
    pointer(plainHandle, 'pointerdown', { pointerId: 63, clientX: 600, clientY: 200 })
    pointer(window, 'pointermove', { pointerId: 63, clientX: 900, clientY: 320 })
    pointer(window, 'pointerup', { pointerId: 63 })
    await nextTick()
    expect(localStorage.getItem(positionKeyFor('xl', 'dzfloating'))).not.toBeNull()
    expect(localStorage.getItem(positionKeyFor('xl', SCOPED))).toBe(scopedRawBefore)
    plain.unmount()

    // 控制台浮窗重新打开：恢复自己 scope 保存的位置
    const scopedAgain = mountScoped(SCOPED)
    await nextTick()
    expect(pane(scopedAgain).style.left).toBe(scopedLeft)
    expect(pane(scopedAgain).style.top).toBe(scopedTop)
    scopedAgain.unmount()
  })

  it('键盘微调与重置位置同样按 storageScope 写入，不触碰默认前缀', async () => {
    const scoped = mountScoped(SCOPED)
    await nextTick()
    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!
    handle.focus()
    handle.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowLeft', bubbles: true }))
    await nextTick()
    expect(localStorage.getItem(positionKeyFor('xl', SCOPED))).not.toBeNull()
    expect(localStorage.getItem(positionKeyFor('xl', 'dzfloating'))).toBeNull()

    document.querySelector<HTMLElement>('[data-test="floating-window-reset"]')!.click()
    await nextTick()
    expect(localStorage.getItem(positionKeyFor('xl', SCOPED))).not.toBeNull()
    expect(localStorage.getItem(positionKeyFor('xl', 'dzfloating'))).toBeNull()
    scoped.unmount()
  })
})

// 可调尺寸（#1174，契约 rest §4 / DESIGN.md「Resizable」）：opt-in 的 resize 能力只在
// 调用方显式开启时出现；默认 560×600 高度真正生效并夹视口、最小 360×320、最大视口−48；
// 右/下边与右下角三个拖动把手；键盘微调与重置；尺寸按窗口 scope + 视口档位本机记忆；
// 手机底部面板不可调、非 resizable（如下单板）保持固定尺寸。
describe('FloatingWindow 可调尺寸（#1174）', () => {
  const CONSOLE_SIZE = { width: 560, height: 600 }
  const SCOPED = 'dzstrategyconsole'

  const floatingWindowSource = readFileSync(
    join(dirname(fileURLToPath(import.meta.url)), '..', 'FloatingWindow.vue'),
    'utf8',
  )
  const styleRuleBody = createStyleRuleBody(floatingWindowSource, 'FloatingWindow.vue')
  const mediaBlock = createMediaBlock(floatingWindowSource, 'FloatingWindow.vue')

  beforeEach(() => {
    localStorage.clear()
  })

  afterEach(() => {
    try {
      localStorage.clear()
    } catch {
      /* 被 stub 屏蔽的用例自行还原 localStorage */
    }
  })

  function mountResizable(extra: Record<string, unknown> = {}): VueWrapper {
    return mount(FloatingWindow, {
      props: {
        open: true,
        title: '浮窗',
        resizable: true,
        size: CONSOLE_SIZE,
        ...extra,
      },
      slots: { default: '<div class="slot-content">内容</div>' },
      global: { stubs },
      attachTo: document.body,
    })
  }

  function handleFor(selector: string): HTMLElement {
    const el = document.querySelector<HTMLElement>(`[data-test="${selector}"]`)
    expect(el, `缺少缩放手柄 ${selector}`).not.toBeNull()
    return el!
  }

  function dragHandle(
    selector: string,
    delta: { dx?: number; dy?: number },
    pointerId = 101,
  ): void {
    const handle = handleFor(selector)
    pointer(handle, 'pointerdown', { pointerId, clientX: 500, clientY: 500 })
    pointer(window, 'pointermove', {
      pointerId,
      clientX: 500 + (delta.dx ?? 0),
      clientY: 500 + (delta.dy ?? 0),
    })
    pointer(window, 'pointerup', { pointerId })
  }

  it('默认不开 resizable：不渲染缩放手柄、不写死高度（固定尺寸调用方不受影响）', async () => {
    setViewport(1280, 800)
    wrapper = mountWindow()
    await nextTick()
    const el = pane(wrapper)
    expect(el.style.width).toBe('420px')
    expect(el.style.height).toBe('')
    expect(el.classList.contains('is-resizable')).toBe(false)
    expect(document.querySelector('[data-test="floating-window-resize-right"]')).toBeNull()
    expect(document.querySelector('[data-test="floating-window-resize-bottom"]')).toBeNull()
    expect(document.querySelector('[data-test="floating-window-resize-corner"]')).toBeNull()
    expect(document.querySelector('[data-test="floating-window-grip"]')).toBeNull()
  })

  it('显式 resizable=false（下单板形态 size 400×413）同样不可调、无高度内联', async () => {
    setViewport(1280, 800)
    wrapper = mountResizable({ resizable: false, size: { width: 400, height: 413 } })
    await nextTick()
    const el = pane(wrapper)
    expect(el.style.width).toBe('400px')
    expect(el.style.height).toBe('')
    expect(el.classList.contains('is-resizable')).toBe(false)
    expect(document.querySelector('[data-test="floating-window-resize-right"]')).toBeNull()
    expect(document.querySelector('[data-test="floating-window-resize-bottom"]')).toBeNull()
    expect(document.querySelector('[data-test="floating-window-resize-corner"]')).toBeNull()
  })

  it('桌面默认 560×600：高度真正生效，并渲染右边缘 / 下边缘 / 右下角三个手柄', async () => {
    setViewport(1280, 800)
    wrapper = mountResizable()
    await nextTick()
    const el = pane(wrapper)
    expect(el.style.width).toBe('560px')
    expect(el.style.height).toBe('600px')
    expect(el.classList.contains('is-resizable')).toBe(true)
    expect(handleFor('floating-window-resize-right').getAttribute('aria-label')).toContain('宽')
    expect(handleFor('floating-window-resize-bottom').getAttribute('aria-label')).toContain('高')
    expect(handleFor('floating-window-resize-corner').getAttribute('aria-label')).toContain('大')
  })

  it('默认高度由 min(600, 视口高−48) 夹紧；视口变高后回到用户尺寸 600（不被上次夹紧值粘住）', async () => {
    setViewport(1280, 600)
    wrapper = mountResizable()
    await nextTick()
    expect(pane(wrapper).style.height).toBe('552px')

    setViewport(1280, 1200)
    await nextTick()
    await nextTick()
    // 视口变高后回到用户尺寸 600（不能被上次夹紧值粘住）
    expect(pane(wrapper).style.height).toBe('600px')
  })

  it('视口变矮时高度重新按 min(600, 视口高−48) 夹紧', async () => {
    setViewport(1280, 800)
    wrapper = mountResizable()
    await nextTick()
    expect(pane(wrapper).style.height).toBe('600px')

    setViewport(1280, 500)
    await nextTick()
    await nextTick()
    expect(pane(wrapper).style.height).toBe('452px')
  })

  it('右边缘只改宽、下边缘只改高、右下角同时改宽高', async () => {
    setViewport(1280, 900)
    wrapper = mountResizable()
    await nextTick()

    dragHandle('floating-window-resize-right', { dx: 140, dy: 100 }, 111)
    await nextTick()
    expect(pane(wrapper).style.width).toBe('700px')
    expect(pane(wrapper).style.height).toBe('600px')

    dragHandle('floating-window-resize-bottom', { dx: -100, dy: 120 }, 112)
    await nextTick()
    expect(pane(wrapper).style.width).toBe('700px')
    expect(pane(wrapper).style.height).toBe('720px')

    dragHandle('floating-window-resize-corner', { dx: 50, dy: 50 }, 113)
    await nextTick()
    expect(pane(wrapper).style.width).toBe('750px')
    expect(pane(wrapper).style.height).toBe('770px')

    // 松手后按当前档位写入尺寸记忆
    expect(parseStoredSize(localStorage.getItem(sizeKeyFor('xl', 'dzfloating')))).toEqual({
      width: 750,
      height: 770,
    })
  })

  it('最小 360×320：拖过头被夹在下限', async () => {
    setViewport(1280, 800)
    wrapper = mountResizable()
    await nextTick()
    dragHandle('floating-window-resize-corner', { dx: -2000, dy: -2000 }, 121)
    await nextTick()
    expect(pane(wrapper).style.width).toBe('360px')
    expect(pane(wrapper).style.height).toBe('320px')
    dragHandle('floating-window-resize-right', { dx: -1000 }, 122)
    dragHandle('floating-window-resize-bottom', { dy: -1000 }, 123)
    await nextTick()
    expect(pane(wrapper).style.width).toBe('360px')
    expect(pane(wrapper).style.height).toBe('320px')
  })

  it('最大视口−48：拖过头被夹在 视口宽−48 / 视口高−48', async () => {
    setViewport(1280, 800)
    wrapper = mountResizable()
    await nextTick()
    dragHandle('floating-window-resize-corner', { dx: 5000, dy: 5000 }, 131)
    await nextTick()
    expect(pane(wrapper).style.width).toBe('1232px')
    expect(pane(wrapper).style.height).toBe('752px')
    // 可调窗口整窗不越界：左/上被夹到 视口 − 尺寸 = 48，右/下边贴住视口边
    expect(pane(wrapper).style.left).toBe('48px')
    expect(pane(wrapper).style.top).toBe('48px')
    dragHandle('floating-window-resize-right', { dx: 100 }, 132)
    dragHandle('floating-window-resize-bottom', { dy: 100 }, 133)
    await nextTick()
    expect(pane(wrapper).style.width).toBe('1232px')
    expect(pane(wrapper).style.height).toBe('752px')
  })

  it('短视口下点击手柄（无位移）不写记忆；视口变高后高度回到用户尺寸 600', async () => {
    setViewport(1280, 600)
    wrapper = mountResizable()
    await nextTick()
    expect(pane(wrapper).style.height).toBe('552px')

    dragHandle('floating-window-resize-right', { dx: 0, dy: 0 }, 135)
    await nextTick()
    expect(localStorage.getItem(sizeKeyFor('xl', 'dzfloating'))).toBeNull()
    expect(localStorage.getItem(positionKeyFor('xl', 'dzfloating'))).toBeNull()

    setViewport(1280, 1200)
    await nextTick()
    await nextTick()
    expect(pane(wrapper).style.height).toBe('600px')
  })

  it('短视口下只拖右边缘：未拖的高度保留偏好 600（不被 552 固化），视口变高后恢复 600', async () => {
    setViewport(1280, 600)
    wrapper = mountResizable()
    await nextTick()
    expect(pane(wrapper).style.height).toBe('552px')

    dragHandle('floating-window-resize-right', { dx: 40 }, 136)
    await nextTick()
    expect(pane(wrapper).style.width).toBe('600px')
    expect(pane(wrapper).style.height).toBe('552px')
    // 只写被拖轴 + 未夹紧的偏好：height 仍是 600 而不是 552
    expect(parseStoredSize(localStorage.getItem(sizeKeyFor('xl', 'dzfloating')))).toEqual({
      width: 600,
      height: 600,
    })

    setViewport(1280, 1200)
    await nextTick()
    await nextTick()
    expect(pane(wrapper).style.width).toBe('600px')
    expect(pane(wrapper).style.height).toBe('600px')
  })

  it('短视口下重置写回未夹紧的默认偏好 560×600，视口变高后高度回到 600', async () => {
    setViewport(1280, 600)
    wrapper = mountResizable()
    await nextTick()
    dragHandle('floating-window-resize-right', { dx: 40 }, 137)
    await nextTick()
    document.querySelector<HTMLElement>('[data-test="floating-window-reset"]')!.click()
    await nextTick()
    expect(pane(wrapper).style.width).toBe('560px')
    expect(pane(wrapper).style.height).toBe('552px')
    expect(parseStoredSize(localStorage.getItem(sizeKeyFor('xl', 'dzfloating')))).toEqual({
      width: 560,
      height: 600,
    })

    setViewport(1280, 1200)
    await nextTick()
    await nextTick()
    expect(pane(wrapper).style.height).toBe('600px')
  })

  it('可调窗口拖动标题栏同样保持整窗在视口内（左/上不越界、右/下贴边）', async () => {
    setViewport(1280, 800)
    wrapper = mountResizable()
    await nextTick()
    const titleHandle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!
    pointer(titleHandle, 'pointerdown', { pointerId: 138, clientX: 400, clientY: 100 })
    pointer(window, 'pointermove', { pointerId: 138, clientX: 2000, clientY: 2000 })
    pointer(window, 'pointerup', { pointerId: 138 })
    await nextTick()
    // 560×600 在 1280×800 内：x ∈ [0, 720]、y ∈ [0, 200]
    expect(pane(wrapper).style.left).toBe('720px')
    expect(pane(wrapper).style.top).toBe('200px')
  })

  it('尺寸本机记忆：按 scope + 档位保存、重新打开恢复，换 scope / 换档位互不串用', async () => {
    setViewport(1280, 900)
    const first = mountResizable({ storageScope: SCOPED })
    await nextTick()
    dragHandle('floating-window-resize-corner', { dx: 140, dy: 100 }, 141)
    await nextTick()
    expect(pane(first).style.width).toBe('700px')
    expect(pane(first).style.height).toBe('700px')
    expect(parseStoredSize(localStorage.getItem(sizeKeyFor('xl', SCOPED)))).toEqual({
      width: 700,
      height: 700,
    })
    // 不写默认 scope 键（与下单板 dzfloating 隔离）
    expect(localStorage.getItem(sizeKeyFor('xl', 'dzfloating'))).toBeNull()
    first.unmount()

    // 同 scope 同档位重新打开恢复
    const second = mountResizable({ storageScope: SCOPED })
    await nextTick()
    expect(pane(second).style.width).toBe('700px')
    expect(pane(second).style.height).toBe('700px')
    second.unmount()

    // 同 scope 换档位（md）没有自己的记录 → 用默认尺寸，不改写 xl 记录
    setViewport(900, 900)
    const third = mountResizable({ storageScope: SCOPED })
    await nextTick()
    await nextTick()
    expect(pane(third).style.width).toBe('560px')
    expect(pane(third).style.height).toBe('600px')
    dragHandle('floating-window-resize-corner', { dx: -60, dy: -100 }, 142)
    await nextTick()
    expect(parseStoredSize(localStorage.getItem(sizeKeyFor('md', SCOPED)))).toEqual({
      width: 500,
      height: 500,
    })
    expect(parseStoredSize(localStorage.getItem(sizeKeyFor('xl', SCOPED)))).toEqual({
      width: 700,
      height: 700,
    })
    third.unmount()

    // 回到 xl 档仍恢复自己的记录
    setViewport(1280, 900)
    const fourth = mountResizable({ storageScope: SCOPED })
    await nextTick()
    expect(pane(fourth).style.width).toBe('700px')
    expect(pane(fourth).style.height).toBe('700px')
    fourth.unmount()

    // 不同 scope 不读该记录（下单板默认 scope）
    const plain = mountResizable()
    await nextTick()
    expect(pane(plain).style.width).toBe('560px')
    expect(pane(plain).style.height).toBe('600px')
    plain.unmount()
  })

  it('键盘微调缩放：方向键 ±10px（Shift ±50px）、按轴生效并在边界夹紧，且写入记忆', async () => {
    setViewport(1280, 800)
    wrapper = mountResizable()
    await nextTick()
    const right = handleFor('floating-window-resize-right')
    right.focus()
    expect(document.activeElement).toBe(right)

    right.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowRight', bubbles: true }))
    await nextTick()
    expect(pane(wrapper).style.width).toBe('570px')
    expect(pane(wrapper).style.height).toBe('600px')

    right.dispatchEvent(new KeyboardEvent('keydown', {
      key: 'ArrowRight', shiftKey: true, bubbles: true,
    }))
    await nextTick()
    expect(pane(wrapper).style.width).toBe('620px')

    // 右边缘不响应上下方向键（按轴生效）
    right.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowDown', bubbles: true }))
    await nextTick()
    expect(pane(wrapper).style.width).toBe('620px')
    expect(pane(wrapper).style.height).toBe('600px')

    const bottom = handleFor('floating-window-resize-bottom')
    bottom.focus()
    bottom.dispatchEvent(new KeyboardEvent('keydown', {
      key: 'ArrowUp', shiftKey: true, bubbles: true,
    }))
    await nextTick()
    expect(pane(wrapper).style.height).toBe('550px')

    const corner = handleFor('floating-window-resize-corner')
    corner.focus()
    corner.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowLeft', bubbles: true }))
    corner.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowDown', bubbles: true }))
    await nextTick()
    expect(pane(wrapper).style.width).toBe('610px')
    expect(pane(wrapper).style.height).toBe('560px')
    expect(parseStoredSize(localStorage.getItem(sizeKeyFor('xl', 'dzfloating')))).toEqual({
      width: 610,
      height: 560,
    })

    // 连续左移夹在最小宽 360
    for (let i = 0; i < 40; i += 1) {
      corner.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowLeft', shiftKey: true, bubbles: true }))
    }
    await nextTick()
    expect(pane(wrapper).style.width).toBe('360px')
  })

  it('重置按钮（resizable）把位置与尺寸都恢复默认并写回记忆', async () => {
    setViewport(1280, 800)
    wrapper = mountResizable()
    await nextTick()
    dragHandle('floating-window-resize-corner', { dx: 140, dy: 100 }, 151)
    await nextTick()
    const titleHandle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!
    pointer(titleHandle, 'pointerdown', { pointerId: 152, clientX: 400, clientY: 100 })
    pointer(window, 'pointermove', { pointerId: 152, clientX: 500, clientY: 180 })
    pointer(window, 'pointerup', { pointerId: 152 })
    await nextTick()
    expect(pane(wrapper).style.left).not.toBe('360px')

    const reset = document.querySelector<HTMLElement>('[data-test="floating-window-reset"]')!
    expect(reset.getAttribute('aria-label')).toBe('重置浮窗位置与尺寸')
    reset.click()
    await nextTick()
    expect(pane(wrapper).style.width).toBe('560px')
    expect(pane(wrapper).style.height).toBe('600px')
    expect(pane(wrapper).style.left).toBe('360px')
    expect(pane(wrapper).style.top).toBe('96px')
    expect(parseStoredSize(localStorage.getItem(sizeKeyFor('xl', 'dzfloating')))).toEqual({
      width: 560,
      height: 600,
    })
    expect(JSON.parse(localStorage.getItem(positionKeyFor('xl', 'dzfloating'))!)).toEqual({
      x: 360,
      y: 96,
    })
  })

  it('平板档缩放后按既有夹紧规则（贴边吸附）重新夹位置', async () => {
    setViewport(900, 900)
    wrapper = mountResizable()
    await nextTick()
    expect(pane(wrapper).classList.contains('ds-floating-window--edge-snapped')).toBe(true)
    expect(pane(wrapper).style.left).toBe('170px')

    dragHandle('floating-window-resize-right', { dx: 400 }, 161)
    await nextTick()
    expect(pane(wrapper).style.width).toBe('852px')
    // 加宽后贴右吸附：x = 视口宽 − 宽 − FLOATING_MARGIN = 900 − 852 − 8
    expect(pane(wrapper).style.left).toBe('40px')
  })

  it('视口缩小后尺寸重新夹紧、位置重新夹在视口内（不越界）', async () => {
    setViewport(1600, 900)
    wrapper = mountResizable()
    await nextTick()
    dragHandle('floating-window-resize-corner', { dx: 940, dy: 200 }, 171)
    await nextTick()
    expect(pane(wrapper).style.width).toBe('1500px')
    expect(pane(wrapper).style.height).toBe('800px')

    setViewport(900, 900)
    await nextTick()
    await nextTick()
    expect(pane(wrapper).classList.contains('ds-floating-window--edge-snapped')).toBe(true)
    expect(pane(wrapper).style.width).toBe('852px')
    expect(pane(wrapper).style.height).toBe('800px')
    // 贴右吸附后左边缘在视口内：40 + 852 = 892 <= 900
    expect(pane(wrapper).style.left).toBe('40px')
  })

  it('手机底部面板：即使开启 resizable 也不可调、不渲染手柄、保持停靠高度', async () => {
    setViewport(600, 800)
    wrapper = mountResizable()
    await nextTick()
    const el = pane(wrapper)
    expect(el.classList.contains('ds-floating-window--bottom-sheet')).toBe(true)
    expect(el.classList.contains('is-resizable')).toBe(false)
    // 可调宿主的手机面板仍铺满停靠高度，面板内的日志内部滚动 / 输入固定底部继续成立（#1173 不回归）
    expect(el.classList.contains('is-fill-body')).toBe(true)
    expect(document.querySelector('[data-test="floating-window-resize-right"]')).toBeNull()
    expect(document.querySelector('[data-test="floating-window-resize-bottom"]')).toBeNull()
    expect(document.querySelector('[data-test="floating-window-resize-corner"]')).toBeNull()
    expect(document.querySelector('[data-test="floating-window-grip"]')).not.toBeNull()
    expect(el.style.height).toBe('360px')
    expect(el.style.width).toBe('')
    expect(localStorage.getItem(sizeKeyFor('sm', 'dzfloating'))).toBeNull()
  })

  it('resizable 窗口的内容区为 flex 列并裁掉溢出（日志区内部滚动、标题/输入不挤走）', () => {
    const rule = styleRuleBody('.ds-floating-window.is-fill-body .ds-floating-window__body')
    expect(rule).toContain('display: flex')
    expect(rule).toContain('flex-direction: column')
    expect(rule).toContain('overflow: hidden')
  })

  it('平板触摸主指针下缩放手柄命中区 ≥44px（pointer: coarse）', () => {
    const coarse = mediaBlock('(pointer: coarse)')
    expect(coarse).toContain('.ds-floating-window__resize-handle--right')
    expect(coarse).toContain('.ds-floating-window__resize-handle--bottom')
    expect(coarse).toContain('.ds-floating-window__resize-handle--corner')
    expect(coarse).toContain('width: var(--spacer-40)')
    expect(coarse).toContain('height: var(--spacer-40)')
  })

  it('localStorage 抛错（隐私模式）时仍按默认尺寸渲染，缩放只在内存生效不崩', async () => {
    setViewport(1280, 800)
    const blocked = {
      getItem() { throw new Error('blocked') },
      setItem() { throw new Error('blocked') },
      removeItem() { throw new Error('blocked') },
      clear() { throw new Error('blocked') },
      key() { return null },
      length: 0,
    }
    vi.stubGlobal('localStorage', blocked)
    wrapper = mountResizable()
    await nextTick()
    expect(pane(wrapper).style.width).toBe('560px')
    expect(pane(wrapper).style.height).toBe('600px')
    dragHandle('floating-window-resize-right', { dx: 40 }, 211)
    await nextTick()
    expect(pane(wrapper).style.width).toBe('600px')
    expect(pane(wrapper).style.height).toBe('600px')
    vi.unstubAllGlobals()
  })

  it('localStorage 未定义（禁用）时尺寸记忆安全回落默认，缩放仍可用', async () => {
    setViewport(1280, 800)
    vi.stubGlobal('localStorage', undefined)
    wrapper = mountResizable()
    await nextTick()
    expect(pane(wrapper).style.width).toBe('560px')
    expect(pane(wrapper).style.height).toBe('600px')
    dragHandle('floating-window-resize-corner', { dx: 40, dy: 40 }, 212)
    await nextTick()
    expect(pane(wrapper).style.width).toBe('600px')
    expect(pane(wrapper).style.height).toBe('640px')
    vi.unstubAllGlobals()
  })
})

// 最大化 / 还原与最小尺寸（#1313，契约 rest §4「策略文件工作区」/ DESIGN.md「Maximize / restore」）：
// opt-in 的 maximizable 默认 false（策略控制台 / 下单板不渲染控件、行为不变）；桌面 / 平板
// 标题栏出现最大化按钮，最大化铺满视口并禁用拖动 / 缩放 / 方向键，还原回到前置几何（或回落
// 记忆 / 默认），重置同时退出最大化；最大化状态按 scope + 档位本机记忆；手机底部面板不启用。
describe('FloatingWindow 最大化 / 还原与最小尺寸（#1313）', () => {
  const FILES_SCOPE = 'dzstrategyfiles'
  const FILE_SIZE = { width: 880, height: 640 }
  const FILE_MIN = { width: 480, height: 360 }

  beforeEach(() => {
    localStorage.clear()
  })

  afterEach(() => {
    try {
      localStorage.clear()
    } catch {
      /* 被 stub 屏蔽的用例自行还原 localStorage */
    }
  })

  function mountWorkspace(extra: Record<string, unknown> = {}): VueWrapper {
    return mount(FloatingWindow, {
      props: {
        open: true,
        title: '策略文件工作区',
        resizable: true,
        maximizable: true,
        minSize: FILE_MIN,
        size: FILE_SIZE,
        storageScope: FILES_SCOPE,
        ...extra,
      },
      slots: { default: '<div class="slot-content">内容</div>' },
      global: { stubs },
      attachTo: document.body,
    })
  }

  function maximizeButton(): HTMLElement | null {
    return document.querySelector<HTMLElement>('[data-test="floating-window-maximize"]')
  }

  function dragTitle(dx: number, dy: number, pointerId = 301): void {
    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!
    pointer(handle, 'pointerdown', { pointerId, clientX: 400, clientY: 100 })
    pointer(window, 'pointermove', { pointerId, clientX: 400 + dx, clientY: 100 + dy })
    pointer(window, 'pointerup', { pointerId })
  }

  function dragResize(dx: number, dy: number, pointerId = 302): void {
    const corner = document.querySelector<HTMLElement>('[data-test="floating-window-resize-corner"]')!
    pointer(corner, 'pointerdown', { pointerId, clientX: 500, clientY: 500 })
    pointer(window, 'pointermove', { pointerId, clientX: 500 + dx, clientY: 500 + dy })
    pointer(window, 'pointerup', { pointerId })
  }

  it('默认不开启最大化：不渲染最大化按钮、无 is-maximized / data-maximized', async () => {
    setViewport(1280, 800)
    wrapper = mountWindow()
    await nextTick()
    const el = pane(wrapper)
    expect(maximizeButton()).toBeNull()
    expect(el.classList.contains('is-maximized')).toBe(false)
    expect(el.hasAttribute('data-maximized')).toBe(false)
  })

  it('策略控制台场景（resizable=true、maximizable 未传）：无最大化按钮，既有尺寸行为不变', async () => {
    setViewport(1280, 800)
    wrapper = mount(FloatingWindow, {
      props: {
        open: true,
        title: '策略控制台',
        resizable: true,
        size: { width: 560, height: 600 },
        storageScope: 'dzstrategyconsole',
      },
      slots: { default: '<div class="slot-content">内容</div>' },
      global: { stubs },
      attachTo: document.body,
    })
    await nextTick()
    const el = pane(wrapper)
    expect(maximizeButton()).toBeNull()
    expect(el.classList.contains('is-maximized')).toBe(false)
    expect(el.hasAttribute('data-maximized')).toBe(false)
    expect(el.style.width).toBe('560px')
    expect(el.style.height).toBe('600px')
    expect(document.querySelector('[data-test="floating-window-reset"]')!.getAttribute('aria-label'))
      .toBe('重置浮窗位置与尺寸')
  })

  it('开启 maximizable 后桌面渲染最大化按钮：稳定属性、可访问名与图标', async () => {
    setViewport(1280, 800)
    wrapper = mountWorkspace()
    await nextTick()
    const btn = maximizeButton()
    expect(btn).not.toBeNull()
    expect(btn!.tagName).toBe('BUTTON')
    expect(btn!.getAttribute('type')).toBe('button')
    expect(btn!.classList.contains('ds-floating-window__btn')).toBe(true)
    expect(btn!.hasAttribute('data-no-drag')).toBe(true)
    expect(btn!.getAttribute('aria-label')).toBe('最大化浮窗')
    expect(btn!.getAttribute('title')).toBe('最大化')
    expect(btn!.getAttribute('aria-pressed')).toBe('false')
    expect(btn!.querySelector('[data-icon="Expand"]')).not.toBeNull()
    expect(btn!.tabIndex).toBe(0)
    // 按钮位于标题栏重置与关闭之间
    const reset = document.querySelector<HTMLElement>('[data-test="floating-window-reset"]')!
    const close = document.querySelector<HTMLElement>('[data-test="floating-window-close"]')!
    expect(reset.nextElementSibling).toBe(btn)
    expect(btn!.nextElementSibling).toBe(close)
  })

  it('平板档（md）同样启用最大化按钮', async () => {
    setViewport(900, 900)
    wrapper = mountWorkspace()
    await nextTick()
    expect(pane(wrapper).classList.contains('ds-floating-window--edge-snapped')).toBe(true)
    expect(maximizeButton()).not.toBeNull()
  })

  it('点击最大化：根 is-maximized + data-maximized="true" + 行内样式铺满视口，按钮变为还原', async () => {
    setViewport(1280, 800)
    wrapper = mountWorkspace()
    await nextTick()
    maximizeButton()!.click()
    await nextTick()
    const el = pane(wrapper)
    expect(el.classList.contains('is-maximized')).toBe(true)
    expect(el.getAttribute('data-maximized')).toBe('true')
    expect(el.style.left).toBe('0px')
    expect(el.style.top).toBe('0px')
    expect(el.style.width).toBe('1280px')
    expect(el.style.height).toBe('800px')
    const btn = maximizeButton()!
    expect(btn.getAttribute('aria-label')).toBe('还原浮窗')
    expect(btn.getAttribute('title')).toBe('还原')
    expect(btn.getAttribute('aria-pressed')).toBe('true')
    expect(btn.querySelector('[data-icon="arrow-minimize"]')).not.toBeNull()
    // 最大化期间：缩放手柄不渲染，拖动把柄不可聚焦 / 不可拖动
    expect(document.querySelector('[data-test="floating-window-resize-right"]')).toBeNull()
    expect(document.querySelector('[data-test="floating-window-resize-bottom"]')).toBeNull()
    expect(document.querySelector('[data-test="floating-window-resize-corner"]')).toBeNull()
    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!
    expect(handle.classList.contains('is-draggable')).toBe(false)
    expect(handle.getAttribute('tabindex')).toBeNull()
    // 标题栏仍固定可见（还原 / 重置 / 关闭）
    expect(document.querySelector('[data-test="floating-window-reset"]')).not.toBeNull()
    expect(document.querySelector('[data-test="floating-window-close"]')).not.toBeNull()
  })

  it('最大化状态随视口变化保持铺满视口', async () => {
    setViewport(1280, 800)
    wrapper = mountWorkspace()
    await nextTick()
    maximizeButton()!.click()
    await nextTick()
    setViewport(1440, 900)
    await nextTick()
    await nextTick()
    const el = pane(wrapper)
    expect(el.classList.contains('is-maximized')).toBe(true)
    expect(el.getAttribute('data-maximized')).toBe('true')
    expect(el.style.left).toBe('0px')
    expect(el.style.top).toBe('0px')
    expect(el.style.width).toBe('1440px')
    expect(el.style.height).toBe('900px')
  })

  it('还原回到最大化前几何；最大化 / 还原都不覆盖位置与尺寸记忆', async () => {
    setViewport(1280, 900)
    wrapper = mountWorkspace()
    await nextTick()
    dragTitle(100, 40, 311)
    await nextTick()
    dragResize(40, 20, 312)
    await nextTick()
    const before = {
      left: pane(wrapper).style.left,
      top: pane(wrapper).style.top,
      width: pane(wrapper).style.width,
      height: pane(wrapper).style.height,
    }
    expect(before.left).not.toBe('200px')
    expect(before.width).toBe('920px')
    expect(before.height).toBe('660px')
    const posRaw = localStorage.getItem(positionKeyFor('xl', FILES_SCOPE))
    const sizeRaw = localStorage.getItem(sizeKeyFor('xl', FILES_SCOPE))
    expect(posRaw).not.toBeNull()
    expect(sizeRaw).not.toBeNull()

    maximizeButton()!.click()
    await nextTick()
    expect(pane(wrapper).classList.contains('is-maximized')).toBe(true)
    expect(localStorage.getItem(positionKeyFor('xl', FILES_SCOPE))).toBe(posRaw)
    expect(localStorage.getItem(sizeKeyFor('xl', FILES_SCOPE))).toBe(sizeRaw)

    maximizeButton()!.click()
    await nextTick()
    expect(pane(wrapper).classList.contains('is-maximized')).toBe(false)
    expect(pane(wrapper).hasAttribute('data-maximized')).toBe(false)
    expect(pane(wrapper).style.left).toBe(before.left)
    expect(pane(wrapper).style.top).toBe(before.top)
    expect(pane(wrapper).style.width).toBe(before.width)
    expect(pane(wrapper).style.height).toBe(before.height)
    expect(localStorage.getItem(positionKeyFor('xl', FILES_SCOPE))).toBe(posRaw)
    expect(localStorage.getItem(sizeKeyFor('xl', FILES_SCOPE))).toBe(sizeRaw)
    expect(localStorage.getItem(maximizedKeyFor('xl', FILES_SCOPE))).toBe('0')
  })

  it('最大化状态按 scope + 档位写入并在重新打开时恢复；还原回落记忆中的非最大化几何', async () => {
    setViewport(1280, 900)
    wrapper = mountWorkspace()
    await nextTick()
    dragTitle(80, 30, 321)
    await nextTick()
    dragResize(20, 10, 322)
    await nextTick()
    const saved = {
      left: pane(wrapper).style.left,
      top: pane(wrapper).style.top,
      width: pane(wrapper).style.width,
      height: pane(wrapper).style.height,
    }
    expect(saved.left).not.toBe('200px')

    maximizeButton()!.click()
    await nextTick()
    expect(localStorage.getItem(maximizedKeyFor('xl', FILES_SCOPE))).toBe('1')
    // 不写其它 scope 的最大化键
    expect(localStorage.getItem(maximizedKeyFor('xl', 'dzfloating'))).toBeNull()
    expect(localStorage.getItem(maximizedKeyFor('xl', 'dzstrategyconsole'))).toBeNull()

    // 关闭再打开保持最大化记忆
    await wrapper.setProps({ open: false })
    await nextTick()
    await wrapper.setProps({ open: true })
    await nextTick()
    expect(pane(wrapper).classList.contains('is-maximized')).toBe(true)
    expect(pane(wrapper).getAttribute('data-maximized')).toBe('true')
    expect(pane(wrapper).style.width).toBe('1280px')
    expect(pane(wrapper).style.height).toBe('900px')

    // 重新打开后的最大化没有本轮快照：还原回落本档位记忆中的非最大化几何
    maximizeButton()!.click()
    await nextTick()
    expect(pane(wrapper).classList.contains('is-maximized')).toBe(false)
    expect(pane(wrapper).style.left).toBe(saved.left)
    expect(pane(wrapper).style.top).toBe(saved.top)
    expect(pane(wrapper).style.width).toBe(saved.width)
    expect(pane(wrapper).style.height).toBe(saved.height)
    expect(localStorage.getItem(maximizedKeyFor('xl', FILES_SCOPE))).toBe('0')
  })

  it('重新打开恢复最大化且无记忆 / 无快照时，还原回落默认位置与默认尺寸', async () => {
    setViewport(1280, 800)
    wrapper = mountWorkspace()
    await nextTick()
    maximizeButton()!.click()
    await nextTick()
    await wrapper.setProps({ open: false })
    await nextTick()
    await wrapper.setProps({ open: true })
    await nextTick()
    expect(pane(wrapper).classList.contains('is-maximized')).toBe(true)

    maximizeButton()!.click()
    await nextTick()
    expect(pane(wrapper).classList.contains('is-maximized')).toBe(false)
    expect(pane(wrapper).style.left).toBe('200px')
    expect(pane(wrapper).style.top).toBe('96px')
    expect(pane(wrapper).style.width).toBe('880px')
    expect(pane(wrapper).style.height).toBe('640px')
  })

  it('重置：恢复默认位置与尺寸 + 退出最大化并持久化非最大化', async () => {
    setViewport(1280, 900)
    wrapper = mountWorkspace()
    await nextTick()
    dragTitle(100, 40, 331)
    await nextTick()
    dragResize(40, 20, 332)
    await nextTick()
    maximizeButton()!.click()
    await nextTick()
    expect(pane(wrapper).classList.contains('is-maximized')).toBe(true)

    document.querySelector<HTMLElement>('[data-test="floating-window-reset"]')!.click()
    await nextTick()
    const el = pane(wrapper)
    expect(el.classList.contains('is-maximized')).toBe(false)
    expect(el.hasAttribute('data-maximized')).toBe(false)
    expect(el.style.left).toBe('200px')
    expect(el.style.top).toBe('108px')
    expect(el.style.width).toBe('880px')
    expect(el.style.height).toBe('640px')
    expect(maximizeButton()!.getAttribute('aria-label')).toBe('最大化浮窗')
    expect(localStorage.getItem(maximizedKeyFor('xl', FILES_SCOPE))).toBe('0')
    expect(parseStoredSize(localStorage.getItem(sizeKeyFor('xl', FILES_SCOPE)))).toEqual(FILE_SIZE)
    expect(JSON.parse(localStorage.getItem(positionKeyFor('xl', FILES_SCOPE))!)).toEqual({
      x: 200,
      y: 108,
    })
  })

  it('最大化期间拖动 / 方向键 / 缩放都不改变几何、不写位置或尺寸记忆', async () => {
    setViewport(1280, 800)
    wrapper = mountWorkspace()
    await nextTick()
    maximizeButton()!.click()
    await nextTick()

    dragTitle(250, 120, 341)
    await nextTick()
    const handle = document.querySelector<HTMLElement>('.ds-floating-window__handle')!
    handle.dispatchEvent(new KeyboardEvent('keydown', { key: 'ArrowRight', bubbles: true }))
    await nextTick()
    // 缩放手柄不渲染（无手柄可拖 / 无键盘微调入口）
    expect(document.querySelector('[data-test="floating-window-resize-right"]')).toBeNull()
    expect(document.querySelector('[data-test="floating-window-resize-bottom"]')).toBeNull()
    expect(document.querySelector('[data-test="floating-window-resize-corner"]')).toBeNull()

    const el = pane(wrapper)
    expect(el.classList.contains('is-maximized')).toBe(true)
    expect(el.style.left).toBe('0px')
    expect(el.style.top).toBe('0px')
    expect(el.style.width).toBe('1280px')
    expect(el.style.height).toBe('800px')
    expect(localStorage.getItem(positionKeyFor('xl', FILES_SCOPE))).toBeNull()
    expect(localStorage.getItem(sizeKeyFor('xl', FILES_SCOPE))).toBeNull()
    expect(localStorage.getItem(maximizedKeyFor('xl', FILES_SCOPE))).toBe('1')
  })

  it('手机档（sm）不渲染最大化，不读不写最大化记忆（保持底部面板）', async () => {
    setViewport(600, 800)
    localStorage.setItem(maximizedKeyFor('sm', FILES_SCOPE), '1')
    wrapper = mountWorkspace()
    await nextTick()
    const el = pane(wrapper)
    expect(el.classList.contains('ds-floating-window--bottom-sheet')).toBe(true)
    expect(el.classList.contains('is-maximized')).toBe(false)
    expect(el.hasAttribute('data-maximized')).toBe(false)
    expect(maximizeButton()).toBeNull()
    expect(el.style.width).toBe('')
    expect(el.style.height).toBe('360px')
    // 手机档不把已存值当作最大化态，也不改写它；重置按钮同样不写
    expect(localStorage.getItem(maximizedKeyFor('sm', FILES_SCOPE))).toBe('1')
    document.querySelector<HTMLElement>('[data-test="floating-window-reset"]')!.click()
    await nextTick()
    expect(localStorage.getItem(maximizedKeyFor('sm', FILES_SCOPE))).toBe('1')
  })

  it('minSize：文件工作区传 480×360，拖动与键盘微调都夹在该自定义下限', async () => {
    setViewport(1280, 900)
    wrapper = mountWorkspace()
    await nextTick()
    dragResize(-2000, -2000, 351)
    await nextTick()
    expect(pane(wrapper).style.width).toBe('480px')
    expect(pane(wrapper).style.height).toBe('360px')

    const corner = document.querySelector<HTMLElement>('[data-test="floating-window-resize-corner"]')!
    for (let i = 0; i < 10; i += 1) {
      corner.dispatchEvent(new KeyboardEvent('keydown', {
        key: 'ArrowLeft', shiftKey: true, bubbles: true,
      }))
    }
    await nextTick()
    expect(pane(wrapper).style.width).toBe('480px')
    expect(parseStoredSize(localStorage.getItem(sizeKeyFor('xl', FILES_SCOPE)))).toEqual({
      width: 480,
      height: 360,
    })
  })

  it('最大化按钮键盘可达：原生 button 可聚焦（Tab 序列可达），Enter / Space 经原生 click 切换', async () => {
    setViewport(1280, 800)
    wrapper = mountWorkspace()
    await nextTick()
    const btn = maximizeButton()!
    // 原生 <button type="button"> 天然 Tab 可达、Enter / Space 由浏览器转成 click；
    // 不额外挂 keydown 处理器，避免真实浏览器里一次按键触发两次切换。
    expect(btn.tagName).toBe('BUTTON')
    expect(btn.getAttribute('type')).toBe('button')
    expect(btn.hasAttribute('disabled')).toBe(false)
    expect(btn.tabIndex).toBe(0)
    btn.focus()
    expect(document.activeElement).toBe(btn)

    btn.click()
    await nextTick()
    expect(pane(wrapper).getAttribute('data-maximized')).toBe('true')
    expect(btn.getAttribute('aria-label')).toBe('还原浮窗')
    expect(btn.getAttribute('aria-pressed')).toBe('true')

    btn.click()
    await nextTick()
    expect(pane(wrapper).hasAttribute('data-maximized')).toBe(false)
    expect(btn.getAttribute('aria-label')).toBe('最大化浮窗')
    expect(btn.getAttribute('aria-pressed')).toBe('false')
  })
})
