import { describe, it, expect, beforeEach, vi } from 'vitest'
import { nextTick } from 'vue'
import { mount } from '@vue/test-utils'
import { createPinia, setActivePinia } from 'pinia'
import ToastContainer from '../ToastContainer.vue'
import { useToastStore } from '@/stores/toast'

// toast 撤销入口（#854「恢复默认列设置」）：回执是瞬态 toast + 一个动作按钮，
// 点击后先执行动作（撤销）再关闭该条。判定重点：
// ① 只有带动作的条目才渲染按钮（普通提示不得长出按钮）；
// ② 按钮文案来自 store 里的 action.label（呈现与语义同源）；
// ③ 点击 = run 被调用且该条消失（不能停在屏幕上再点第二次）。

describe('ToastContainer 撤销动作（#854）', () => {
  beforeEach(() => {
    setActivePinia(createPinia())
    vi.useFakeTimers()
    vi.spyOn(performance, 'now').mockImplementation(() => Date.now())
  })

  it('普通 toast 没有动作按钮', async () => {
    const wrapper = mount(ToastContainer)
    useToastStore().success('普通成功提示')
    await nextTick()
    expect(wrapper.find('[data-test="toast-action"]').exists()).toBe(false)

    useToastStore().clear()
    wrapper.unmount()
  })

  it('带动作的 toast 渲染动作按钮；点击执行 run 并关闭该条', async () => {
    const wrapper = mount(ToastContainer)
    const store = useToastStore()
    const run = vi.fn()
    store.show('已恢复默认列设置', 'info', 8000, { label: '撤销', run })
    await nextTick()

    const action = wrapper.get('[data-test="toast-action"]')
    expect(action.text()).toBe('撤销')
    expect(action.attributes('type')).toBe('button')

    await action.trigger('click')
    expect(run).toHaveBeenCalledTimes(1)
    expect(store.items).toHaveLength(0)
    await nextTick()
    expect(wrapper.find('[data-test="toast-action"]').exists()).toBe(false)

    wrapper.unmount()
  })

  it('动作按钮关闭后不再响应（run 只执行一次）', async () => {
    const wrapper = mount(ToastContainer)
    const store = useToastStore()
    const run = vi.fn()
    store.show('已恢复默认列设置', 'info', 8000, { label: '撤销', run })
    await nextTick()

    const action = wrapper.get('[data-test="toast-action"]')
    await action.trigger('click')
    await action.trigger('click')
    expect(run).toHaveBeenCalledTimes(1)
    wrapper.unmount()
  })
})
