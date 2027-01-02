import { describe, it, expect } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { defineComponent, ref } from 'vue'
import SyncCheckbox from '../SyncCheckbox.vue'

// #1377：服务端驱动的复选框沿用 SyncSwitch 的非乐观等待语义：
//   点击只发请求（emit change），视觉状态不先翻；等待期转圈 + 禁用；服务端确认（props.modelValue 更新）
//   后才切换；失败/超时保持原状态。SSR/读屏契约与 SyncSwitch 同口径（真实 checkbox + aria-label）。
describe('SyncCheckbox', () => {
  it('渲染由 modelValue 决定（checked/unchecked）', () => {
    const off = mount(SyncCheckbox, { props: { modelValue: false } })
    expect((off.find('input[type="checkbox"]').element as HTMLInputElement).checked).toBe(false)
    const on = mount(SyncCheckbox, { props: { modelValue: true } })
    expect((on.find('input[type="checkbox"]').element as HTMLInputElement).checked).toBe(true)
  })

  it('点击只 emit change（新值），DOM checked 立即回到旧 modelValue（不乐观翻转）', async () => {
    const wrapper = mount(SyncCheckbox, { props: { modelValue: false } })
    const input = wrapper.find('input[type="checkbox"]')
    await input.setValue(true)
    expect(wrapper.emitted('change')).toEqual([[true]])
    expect((input.element as HTMLInputElement).checked).toBe(false)
  })

  it('等待期（pending）：转圈类、input 禁用、不重复 emit、checked 保持旧值', async () => {
    const wrapper = mount(SyncCheckbox, { props: { modelValue: true, pending: true } })
    expect(wrapper.find('label').classes()).toContain('ds-check--pending')
    const input = wrapper.find('input[type="checkbox"]')
    expect((input.element as HTMLInputElement).disabled).toBe(true)
    await input.trigger('change')
    expect(wrapper.emitted('change')).toBeUndefined()
    expect((input.element as HTMLInputElement).checked).toBe(true)
  })

  it('disabled：input 禁用且不 emit', async () => {
    const wrapper = mount(SyncCheckbox, { props: { modelValue: false, disabled: true } })
    const input = wrapper.find('input[type="checkbox"]')
    expect((input.element as HTMLInputElement).disabled).toBe(true)
    await input.trigger('change')
    expect(wrapper.emitted('change')).toBeUndefined()
  })

  it('label prop 落到 aria-label；未传时不产生空名称', () => {
    const named = mount(SyncCheckbox, { props: { modelValue: false, label: '启用前置 tcp://1.2.3.4' } })
    expect(named.find('input[type="checkbox"]').attributes('aria-label')).toBe('启用前置 tcp://1.2.3.4')
    const unnamed = mount(SyncCheckbox, { props: { modelValue: false } })
    expect(unnamed.find('input[type="checkbox"]').attributes('aria-label')).toBeUndefined()
  })

  it('attrs 透传到根 label（调用点的 title 原因 / class hook 生效）', () => {
    const wrapper = mount(SyncCheckbox, {
      props: { modelValue: false },
      attrs: { title: '需在未登录状态下操作', class: 'front-table__check ds-check--dense' },
    })
    const label = wrapper.find('label')
    expect(label.attributes('title')).toBe('需在未登录状态下操作')
    expect(label.classes()).toContain('ds-check')
    expect(label.classes()).toContain('front-table__check')
    expect(label.classes()).toContain('ds-check--dense')
  })

  it('视觉盒（焦点环归属）始终是 input 的紧邻下一兄弟', () => {
    const wrapper = mount(SyncCheckbox, { props: { modelValue: false } })
    const children = wrapper.find('label').element.children
    expect(children[0].tagName).toBe('INPUT')
    expect(children[1].className).toContain('ds-check__box')
  })

  it('非乐观闭环：服务端确认后才翻、失败/超时保持原状态', async () => {
    let resolveOp: (() => void) | undefined
    const rejectOp: { fn?: () => void } = {}
    const Parent = defineComponent({
      components: { SyncCheckbox },
      setup() {
        const model = ref(false)
        const pending = ref(false)
        const calls: boolean[] = []
        async function onChange(next: boolean): Promise<void> {
          pending.value = true
          calls.push(next)
          try {
            await new Promise<void>((resolve, reject) => {
              resolveOp = resolve
              rejectOp.fn = () => reject(new Error('timeout'))
            })
            model.value = next // 服务端确认回推
          } catch {
            // 失败/超时：model 不变
          } finally {
            pending.value = false
          }
        }
        return { model, pending, calls, onChange }
      },
      template: '<SyncCheckbox :model-value="model" :pending="pending" label="启用" @change="onChange" />',
    })
    const wrapper = mount(Parent)
    const input = () => wrapper.find('input[type="checkbox"]')
    const label = () => wrapper.find('label')

    // 点击：发请求、进入等待态、checked 仍是旧值 false
    await input().setValue(true)
    await wrapper.vm.$nextTick()
    expect(wrapper.vm.calls).toEqual([true])
    expect(label().classes()).toContain('ds-check--pending')
    expect((input().element as HTMLInputElement).checked).toBe(false)
    expect((input().element as HTMLInputElement).disabled).toBe(true)

    // 服务端确认后才翻
    resolveOp!()
    await flushPromises()
    expect(wrapper.vm.model).toBe(true)
    expect(label().classes()).not.toContain('ds-check--pending')
    expect((input().element as HTMLInputElement).checked).toBe(true)

    // 失败/超时：保持原状态 true 不翻到 false
    await input().setValue(false)
    await wrapper.vm.$nextTick()
    expect(wrapper.vm.calls).toEqual([true, false])
    expect(label().classes()).toContain('ds-check--pending')
    expect((input().element as HTMLInputElement).checked).toBe(true)
    rejectOp.fn!()
    await flushPromises()
    expect(wrapper.vm.model).toBe(true)
    expect(label().classes()).not.toContain('ds-check--pending')
    expect((input().element as HTMLInputElement).checked).toBe(true)
  })
})
