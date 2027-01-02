import { describe, it, expect } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { defineComponent, ref } from 'vue'
import SyncRadio from '../SyncRadio.vue'

// #1377：服务端驱动的单选框沿用 SyncSwitch 的非乐观等待语义（BrokerCard 的「当前选中经纪商」
// radio 是现存唯一服务端驱动单选）：点击只发请求、等待期转圈且禁用、镜像/服务端确认后才选中，
// 失败/超时保持旧选中，不把「选中」先画出来。
describe('SyncRadio', () => {
  it('渲染由 modelValue 决定，name 透传到 input（同组互斥）', () => {
    const on = mount(SyncRadio, { props: { modelValue: true, name: 'current-broker-1' } })
    const input = on.find('input[type="radio"]')
    expect((input.element as HTMLInputElement).checked).toBe(true)
    expect(input.attributes('name')).toBe('current-broker-1')
    const off = mount(SyncRadio, { props: { modelValue: false, name: 'current-broker-1' } })
    expect((off.find('input[type="radio"]').element as HTMLInputElement).checked).toBe(false)
  })

  it('点击未选中项只 emit change(true)，DOM checked 立即回到旧 modelValue（不乐观选中）', async () => {
    const wrapper = mount(SyncRadio, { props: { modelValue: false } })
    const input = wrapper.find('input[type="radio"]')
    await input.setValue(true)
    expect(wrapper.emitted('change')).toEqual([[true]])
    expect((input.element as HTMLInputElement).checked).toBe(false)
  })

  it('等待期（pending）：带 ds-radio--pending、input 禁用、不重复 emit、选中态保持旧值', async () => {
    const wrapper = mount(SyncRadio, { props: { modelValue: false, pending: true } })
    expect(wrapper.find('label').classes()).toContain('ds-radio--pending')
    const input = wrapper.find('input[type="radio"]')
    expect((input.element as HTMLInputElement).disabled).toBe(true)
    await input.trigger('change')
    expect(wrapper.emitted('change')).toBeUndefined()
    expect((input.element as HTMLInputElement).checked).toBe(false)
  })

  it('disabled：input 禁用且不 emit', async () => {
    const wrapper = mount(SyncRadio, { props: { modelValue: false, disabled: true } })
    const input = wrapper.find('input[type="radio"]')
    expect((input.element as HTMLInputElement).disabled).toBe(true)
    await input.trigger('change')
    expect(wrapper.emitted('change')).toBeUndefined()
  })

  it('label prop 落到 aria-label；attrs 透传到根 label（title 原因 / class hook）', () => {
    const wrapper = mount(SyncRadio, {
      props: { modelValue: false, label: '设为当前选中：A券商' },
      attrs: { title: '需在未登录状态下操作', class: 'broker-card__radio' },
    })
    const input = wrapper.find('input[type="radio"]')
    expect(input.attributes('aria-label')).toBe('设为当前选中：A券商')
    const label = wrapper.find('label')
    expect(label.classes()).toContain('ds-radio')
    expect(label.classes()).toContain('broker-card__radio')
    expect(label.attributes('title')).toBe('需在未登录状态下操作')
  })

  it('视觉圆点（焦点环归属）始终是 input 的紧邻下一兄弟', () => {
    const wrapper = mount(SyncRadio, { props: { modelValue: false } })
    const children = wrapper.find('label').element.children
    expect(children[0].tagName).toBe('INPUT')
    expect(children[1].className).toContain('ds-radio__dot')
  })

  it('非乐观闭环：服务端确认后才选中、失败/超时保持原选中', async () => {
    let resolveOp: (() => void) | undefined
    const rejectOp: { fn?: () => void } = {}
    const makeHarness = (result: 'confirm' | 'fail') => {
      const Parent = defineComponent({
        components: { SyncRadio },
        setup() {
          const model = ref(false)
          const pending = ref(false)
          async function onChange(): Promise<void> {
            pending.value = true
            try {
              await new Promise<void>((resolve, reject) => {
                if (result === 'confirm') resolveOp = resolve
                else rejectOp.fn = () => reject(new Error('timeout'))
              })
              if (result === 'confirm') model.value = true
            } catch {
              // 失败/超时：model 不变
            } finally {
              pending.value = false
            }
          }
          return { model, pending, onChange }
        },
        template: '<SyncRadio :model-value="model" :pending="pending" label="当前选中" @change="onChange" />',
      })
      return { Parent, resolve: () => resolveOp?.(), reject: () => rejectOp.fn?.() }
    }

    const confirmHarness = makeHarness('confirm')
    const wrapper = mount(confirmHarness.Parent)
    const input = () => wrapper.find('input[type="radio"]')
    const label = () => wrapper.find('label')

    await input().setValue(true)
    await wrapper.vm.$nextTick()
    expect(label().classes()).toContain('ds-radio--pending')
    expect((input().element as HTMLInputElement).checked).toBe(false)
    expect((input().element as HTMLInputElement).disabled).toBe(true)

    confirmHarness.resolve()
    await flushPromises()
    expect(wrapper.vm.model).toBe(true)
    expect(label().classes()).not.toContain('ds-radio--pending')
    expect((input().element as HTMLInputElement).checked).toBe(true)

    // 失败：在「未选中」镜像上点击但被拒绝 → 保持未选中且无 pending 残留
    const failHarness = makeHarness('fail')
    const w2 = mount(failHarness.Parent)
    await w2.find('input[type="radio"]').setValue(true)
    await w2.vm.$nextTick()
    expect(w2.find('label').classes()).toContain('ds-radio--pending')
    expect((w2.find('input[type="radio"]').element as HTMLInputElement).checked).toBe(false)
    failHarness.reject()
    await flushPromises()
    expect(w2.vm.model).toBe(false)
    expect((w2.find('input[type="radio"]').element as HTMLInputElement).checked).toBe(false)
    expect(w2.find('label').classes()).not.toContain('ds-radio--pending')
  })
})
