import { describe, it, expect } from 'vitest'
import { mount } from '@vue/test-utils'
import SegmentedControl from '../SegmentedControl.vue'

// #1378：共享分段控件（模式切换）。
// 语义沿用 #323 的决定：模式切换是按钮组（role="group" + aria-pressed），不伪造 ARIA tabs
// （无 role="tablist"/"tab"、无 tabindex）；选中/禁用/同值点击的 emit 契约由本 spec 钉住。
interface SegOption {
  value: string
  label: string
  disabled?: boolean
  dataTest?: string
}

const OPTIONS: readonly SegOption[] = [
  { value: 'realtime', label: '实时', dataTest: 'monitor-tab-realtime' },
  { value: 'history', label: '历史', dataTest: 'monitor-tab-history' },
  { value: 'config', label: '配置', disabled: true, dataTest: 'monitor-tab-config' },
]

describe('SegmentedControl', () => {
  it('渲染为按钮组：根 role="group" + .ds-segmented，选项是 type="button" 的 .ds-segmented__item', () => {
    const wrapper = mount(SegmentedControl, {
      props: { modelValue: 'realtime', options: OPTIONS, label: '监控视图' },
    })
    const root = wrapper.find('.ds-segmented')
    expect(root.exists()).toBe(true)
    expect(root.attributes('role')).toBe('group')
    expect(root.attributes('aria-label')).toBe('监控视图')
    const items = wrapper.findAll('.ds-segmented__item')
    expect(items).toHaveLength(3)
    for (const item of items) {
      expect(item.element.tagName).toBe('BUTTON')
      expect(item.attributes('type')).toBe('button')
    }
    expect(wrapper.text()).toContain('实时')
    expect(wrapper.text()).toContain('历史')
    expect(wrapper.text()).toContain('配置')
  })

  it('选中态：当前值为 aria-pressed="true" + is-active，其余为 aria-pressed="false" 且无 is-active', () => {
    const wrapper = mount(SegmentedControl, {
      props: { modelValue: 'history', options: OPTIONS },
    })
    const items = wrapper.findAll('.ds-segmented__item')
    expect(items[0].attributes('aria-pressed')).toBe('false')
    expect(items[0].classes()).not.toContain('is-active')
    expect(items[1].attributes('aria-pressed')).toBe('true')
    expect(items[1].classes()).toContain('is-active')
    expect(items[2].attributes('aria-pressed')).toBe('false')
    expect(items[2].classes()).not.toContain('is-active')
  })

  it('点击未选中项 emit update:modelValue（新值）', async () => {
    const wrapper = mount(SegmentedControl, {
      props: { modelValue: 'realtime', options: OPTIONS },
    })
    await wrapper.findAll('.ds-segmented__item')[1].trigger('click')
    expect(wrapper.emitted('update:modelValue')).toEqual([['history']])
  })

  it('点击已选中项不 emit', async () => {
    const wrapper = mount(SegmentedControl, {
      props: { modelValue: 'realtime', options: OPTIONS },
    })
    await wrapper.findAll('.ds-segmented__item')[0].trigger('click')
    expect(wrapper.emitted('update:modelValue')).toBeUndefined()
  })

  it('禁用项带 disabled 属性，点击不 emit；其他项仍可点', async () => {
    const wrapper = mount(SegmentedControl, {
      props: { modelValue: 'realtime', options: OPTIONS },
    })
    const disabledItem = wrapper.findAll('.ds-segmented__item')[2]
    expect(disabledItem.attributes('disabled')).toBeDefined()
    await disabledItem.trigger('click')
    expect(wrapper.emitted('update:modelValue')).toBeUndefined()
    await wrapper.findAll('.ds-segmented__item')[1].trigger('click')
    expect(wrapper.emitted('update:modelValue')).toEqual([['history']])
  })

  it('组级 disabled：全部按钮禁用且点击不 emit', async () => {
    const wrapper = mount(SegmentedControl, {
      props: { modelValue: 'realtime', options: OPTIONS, disabled: true },
    })
    const items = wrapper.findAll('.ds-segmented__item')
    for (const item of items) expect(item.attributes('disabled')).toBeDefined()
    await items[1].trigger('click')
    expect(wrapper.emitted('update:modelValue')).toBeUndefined()
  })

  it('label 透传 aria-label，labelledby 透传 aria-labelledby', () => {
    const byLabel = mount(SegmentedControl, {
      props: { modelValue: 'realtime', options: OPTIONS, label: '监控视图' },
    })
    expect(byLabel.find('.ds-segmented').attributes('aria-label')).toBe('监控视图')
    expect(byLabel.find('.ds-segmented').attributes('aria-labelledby')).toBeUndefined()

    const byId = mount(SegmentedControl, {
      props: { modelValue: 'realtime', options: OPTIONS, labelledby: 'action-label' },
    })
    expect(byId.find('.ds-segmented').attributes('aria-labelledby')).toBe('action-label')
    expect(byId.find('.ds-segmented').attributes('aria-label')).toBeUndefined()
  })

  it('dataTest 落到 data-test；未传时不生成空 data-test', () => {
    const wrapper = mount(SegmentedControl, {
      props: { modelValue: 'realtime', options: OPTIONS },
    })
    const items = wrapper.findAll('.ds-segmented__item')
    expect(items[0].attributes('data-test')).toBe('monitor-tab-realtime')
    expect(items[1].attributes('data-test')).toBe('monitor-tab-history')
    const bare = mount(SegmentedControl, {
      props: { modelValue: 'a', options: [{ value: 'a', label: 'A' }, { value: 'b', label: 'B' }] },
    })
    expect(bare.findAll('.ds-segmented__item')[0].attributes('data-test')).toBeUndefined()
  })

  it('数值泛型值原样 emit（T extends string | number）', async () => {
    const wrapper = mount(SegmentedControl, {
      props: {
        modelValue: 0,
        options: [
          { value: 0, label: '全部' },
          { value: 1, label: '仅启用' },
        ],
      },
    })
    const items = wrapper.findAll('.ds-segmented__item')
    expect(items[0].attributes('aria-pressed')).toBe('true')
    await items[1].trigger('click')
    expect(wrapper.emitted('update:modelValue')).toEqual([[1]])
  })

  it('不伪造 ARIA tabs：无 role="tablist"/"tab"、无 tabindex（#323 决定）', () => {
    const wrapper = mount(SegmentedControl, {
      props: { modelValue: 'realtime', options: OPTIONS, label: '监控视图' },
    })
    expect(wrapper.find('[role="tablist"]').exists()).toBe(false)
    expect(wrapper.find('[role="tab"]').exists()).toBe(false)
    expect(wrapper.findAll('[tabindex]')).toHaveLength(0)
    // 根的唯一角色是按钮组 role="group"（不是 tablist）
    expect(wrapper.attributes('role')).toBe('group')
  })

  it('本地布局 hook 类透传到根（class 落到 .ds-segmented 根）', () => {
    const wrapper = mount(SegmentedControl, {
      props: { modelValue: 'realtime', options: OPTIONS },
      attrs: { class: 'monitor-view__view-switch' },
    })
    const root = wrapper.find('.ds-segmented')
    expect(root.classes()).toContain('monitor-view__view-switch')
  })
})
