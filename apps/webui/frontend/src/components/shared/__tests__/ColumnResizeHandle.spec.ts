import { describe, it, expect } from 'vitest'
import { mount } from '@vue/test-utils'
import ColumnResizeHandle from '../ColumnResizeHandle.vue'
import {
  COLUMN_WIDTH_OVERRIDE_MAX,
  COLUMN_WIDTH_OVERRIDE_MIN,
} from '@/composables/columnWidthEngine'

// 共享列宽手柄（#1175）：单一根 `<span class="ds-col-resizer">`，承载拖拽 / 键盘微调 / 双击重置
// 三个事件出口与 WAI-ARIA separator 语义；`min` / `max` 缺省取共享引擎的覆盖常量（64 / 1200）。
// #1304：悬停 `title` 与可访问名都说明「双击恢复自动列宽」，双击本身仍是清覆盖回自适应 / 无覆盖 no-op。
// 断言真实 DOM 属性与真实事件（defaultPrevented / 父节点是否收到冒泡 / emitted payload），
// 不依赖内部实现。jsdom 的 `cancelBubble` 不反映 stopPropagation，因此用父节点监听器观察冒泡。
// 模板首行是 eslint 豁免注释（注释节点与根 span 同为根节点 → 用 `wrapper.get('.ds-col-resizer')`
// 取实际的根元素再做属性 / 事件断言）。

function mountHandle(props: {
  label?: string
  width?: number
  min?: number
  max?: number
  testId?: string
} = {}) {
  const wrapper = mount(ColumnResizeHandle, {
    props: { label: '价格', width: 136, ...props },
  })
  return { wrapper, root: wrapper.get('.ds-col-resizer') }
}

/** 在挂载容器（手柄父节点）上挂监听，返回收到的冒泡事件；用于观察 `.stop` 是否生效 */
function watchBubbles(root: { element: Element }, type: string): Event[] {
  const seen: Event[] = []
  root.element.parentElement!.addEventListener(type, event => { seen.push(event) })
  return seen
}

describe('ColumnResizeHandle 共享列宽手柄', () => {
  it('渲染单一根 span.ds-col-resizer，WAI-ARIA separator 语义与属性齐全', () => {
    const { wrapper, root } = mountHandle()
    expect(wrapper.findAll('.ds-col-resizer')).toHaveLength(1)
    expect(root.element.tagName).toBe('SPAN')
    expect(root.classes()).toEqual(['ds-col-resizer'])
    expect(wrapper.findAll('span')).toHaveLength(1)
    expect(root.attributes('role')).toBe('separator')
    expect(root.attributes('aria-orientation')).toBe('vertical')
    expect(root.attributes('tabindex')).toBe('0')
    expect(root.attributes('aria-label')).toBe('调整 价格 列宽，双击恢复自动列宽')
    expect(root.attributes('title')).toBe('调整 价格 列宽，双击恢复自动列宽')
    expect(root.attributes('aria-valuenow')).toBe('136')
    // min / max 缺省取引擎常量（64 / 1200）
    expect(root.attributes('aria-valuemin')).toBe(String(COLUMN_WIDTH_OVERRIDE_MIN))
    expect(root.attributes('aria-valuemax')).toBe(String(COLUMN_WIDTH_OVERRIDE_MAX))
    expect(root.attributes('aria-valuemin')).toBe('64')
    expect(root.attributes('aria-valuemax')).toBe('1200')
    // 未传 testId 时不渲染 data-test（不留空属性）
    expect(root.attributes('data-test')).toBeUndefined()
  })

  it('固定值 props：label / width / min / max / testId 原样落到属性，width 变化同步 aria-valuenow', async () => {
    const { wrapper, root } = mountHandle({
      label: '账户', width: 260, min: 100, max: 800, testId: 'x-resize-account',
    })
    expect(root.attributes('aria-label')).toBe('调整 账户 列宽，双击恢复自动列宽')
    expect(root.attributes('title')).toBe('调整 账户 列宽，双击恢复自动列宽')
    expect(root.attributes('aria-valuenow')).toBe('260')
    expect(root.attributes('aria-valuemin')).toBe('100')
    expect(root.attributes('aria-valuemax')).toBe('800')
    expect(root.attributes('data-test')).toBe('x-resize-account')

    await wrapper.setProps({ width: 320 })
    expect(root.attributes('aria-valuenow')).toBe('320')
  })

  it('mousedown：emit start(MouseEvent)、preventDefault、stopPropagation', () => {
    const { wrapper, root } = mountHandle()
    const bubbled = watchBubbles(root, 'mousedown')
    const event = new MouseEvent('mousedown', { bubbles: true, cancelable: true, clientX: 42, button: 0 })
    root.element.dispatchEvent(event)

    const emitted = wrapper.emitted('start')
    expect(emitted).toHaveLength(1)
    expect(emitted![0]).toEqual([event])
    expect((emitted![0]![0] as MouseEvent).clientX).toBe(42)
    expect(event.defaultPrevented).toBe(true)
    expect(bubbled).toEqual([])
    expect(wrapper.emitted('reset')).toBeUndefined()
    expect(wrapper.emitted('nudge')).toBeUndefined()
  })

  it('dblclick：emit reset（无参数）、preventDefault、stopPropagation', () => {
    const { wrapper, root } = mountHandle()
    const bubbled = watchBubbles(root, 'dblclick')
    const event = new MouseEvent('dblclick', { bubbles: true, cancelable: true })
    root.element.dispatchEvent(event)

    expect(wrapper.emitted('reset')).toEqual([[]])
    expect(event.defaultPrevented).toBe(true)
    expect(bubbled).toEqual([])
    expect(wrapper.emitted('start')).toBeUndefined()
  })

  it('ArrowLeft / ArrowRight：emit nudge(KeyboardEvent) 并 preventDefault；keydown 停止冒泡', () => {
    const { wrapper, root } = mountHandle()
    const bubbled = watchBubbles(root, 'keydown')
    for (const key of ['ArrowLeft', 'ArrowRight']) {
      const event = new KeyboardEvent('keydown', { key, bubbles: true, cancelable: true })
      root.element.dispatchEvent(event)
      const nudges = wrapper.emitted('nudge')!
      const last = nudges[nudges.length - 1]!
      expect(last).toEqual([event])
      expect((last[0] as KeyboardEvent).key).toBe(key)
      expect(event.defaultPrevented).toBe(true)
      expect(bubbled).toEqual([])
    }
    expect(wrapper.emitted('nudge')).toHaveLength(2)
  })

  it('其它键不 emit nudge（但 keydown 仍停止冒泡、不 preventDefault）', () => {
    const { wrapper, root } = mountHandle()
    const bubbled = watchBubbles(root, 'keydown')
    for (const key of ['ArrowUp', 'ArrowDown', 'Enter', ' ', 'a']) {
      const event = new KeyboardEvent('keydown', { key, bubbles: true, cancelable: true })
      root.element.dispatchEvent(event)
      expect(event.defaultPrevented).toBe(false)
      expect(bubbled).toEqual([])
    }
    expect(wrapper.emitted('nudge')).toBeUndefined()
    expect(wrapper.emitted('start')).toBeUndefined()
    expect(wrapper.emitted('reset')).toBeUndefined()
  })

  it('click 停止冒泡（避免触发表头排序），不 emit 任何事件', () => {
    const { wrapper, root } = mountHandle()
    const bubbled = watchBubbles(root, 'click')
    const event = new MouseEvent('click', { bubbles: true, cancelable: true })
    root.element.dispatchEvent(event)
    expect(bubbled).toEqual([])
    expect(event.defaultPrevented).toBe(false)
    // `@click.stop` 在 VTU 里可能被记为原生 click 事件；这里只断言未 emit 组件契约事件
    expect(wrapper.emitted('start')).toBeUndefined()
    expect(wrapper.emitted('reset')).toBeUndefined()
    expect(wrapper.emitted('nudge')).toBeUndefined()
  })
})
