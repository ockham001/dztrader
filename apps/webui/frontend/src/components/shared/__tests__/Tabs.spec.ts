import { describe, it, expect } from 'vitest'
import { mount } from '@vue/test-utils'
import Tabs from '../Tabs.vue'

// #1378：共享页签条（视图分区切换）。
// 根 role="group" + aria-pressed（不伪造 ARIA tabs）；按钮静态类 .ds-tab、选中态 is-active、
// 计数徽标 .ds-tab__count 由组件统一渲染；禁用/同值点击的 emit 契约由本 spec 钉住。
interface TabItem {
  value: string
  label: string
  disabled?: boolean
  dataTest?: string
  count?: string | number
}

const ITEMS: readonly TabItem[] = [
  { value: 'viewer', label: '查看', dataTest: 'log-tab-viewer' },
  { value: 'analysis', label: '分析', dataTest: 'log-tab-analysis' },
  { value: 'disabled', label: '归档', disabled: true },
]

const COUNTED: readonly TabItem[] = [
  { value: 'black', label: '黑名单', count: 3 },
  { value: 'white', label: '白名单', count: 0 },
]

describe('Tabs', () => {
  it('渲染为页签条：根 .ds-tabs role="group" + aria-label，按钮是 type="button" 的 .ds-tab', () => {
    const wrapper = mount(Tabs, {
      props: { modelValue: 'viewer', items: ITEMS, label: '日志浏览视图' },
    })
    const root = wrapper.find('.ds-tabs')
    expect(root.exists()).toBe(true)
    expect(root.attributes('role')).toBe('group')
    expect(root.attributes('aria-label')).toBe('日志浏览视图')
    const buttons = wrapper.findAll('button.ds-tab')
    expect(buttons).toHaveLength(3)
    for (const button of buttons) {
      expect(button.attributes('type')).toBe('button')
    }
    expect(buttons[0].text()).toBe('查看')
  })

  it('选中态：当前值 aria-pressed="true" + is-active，其余为 "false"', () => {
    const wrapper = mount(Tabs, {
      props: { modelValue: 'analysis', items: ITEMS },
    })
    const buttons = wrapper.findAll('button.ds-tab')
    expect(buttons[0].attributes('aria-pressed')).toBe('false')
    expect(buttons[0].classes()).not.toContain('is-active')
    expect(buttons[1].attributes('aria-pressed')).toBe('true')
    expect(buttons[1].classes()).toContain('is-active')
    expect(buttons[2].attributes('aria-pressed')).toBe('false')
  })

  it('点击未选中页签 emit update:modelValue', async () => {
    const wrapper = mount(Tabs, {
      props: { modelValue: 'viewer', items: ITEMS },
    })
    await wrapper.findAll('button.ds-tab')[1].trigger('click')
    expect(wrapper.emitted('update:modelValue')).toEqual([['analysis']])
  })

  it('点击已选中页签不 emit', async () => {
    const wrapper = mount(Tabs, {
      props: { modelValue: 'viewer', items: ITEMS },
    })
    await wrapper.findAll('button.ds-tab')[0].trigger('click')
    expect(wrapper.emitted('update:modelValue')).toBeUndefined()
  })

  it('禁用项带 disabled 属性且点击不 emit；组级 disabled 全部禁用', async () => {
    const itemDisabled = mount(Tabs, {
      props: { modelValue: 'viewer', items: ITEMS },
    })
    const disabledBtn = itemDisabled.findAll('button.ds-tab')[2]
    expect(disabledBtn.attributes('disabled')).toBeDefined()
    await disabledBtn.trigger('click')
    expect(itemDisabled.emitted('update:modelValue')).toBeUndefined()

    const groupDisabled = mount(Tabs, {
      props: { modelValue: 'viewer', items: ITEMS, disabled: true },
    })
    const buttons = groupDisabled.findAll('button.ds-tab')
    for (const button of buttons) expect(button.attributes('disabled')).toBeDefined()
    await buttons[1].trigger('click')
    expect(groupDisabled.emitted('update:modelValue')).toBeUndefined()
  })

  it('count 徽标：仅在传入 count 时渲染 .ds-tab__count，数字/字符串原样显示', () => {
    const wrapper = mount(Tabs, {
      props: { modelValue: 'black', items: COUNTED, label: 'IP 名单' },
    })
    const badges = wrapper.findAll('.ds-tab__count')
    expect(badges).toHaveLength(2)
    expect(badges[0].text()).toBe('3')
    expect(badges[1].text()).toBe('0')
    expect(wrapper.findAll('button.ds-tab')[0].text()).toContain('黑名单')

    const noCount = mount(Tabs, {
      props: { modelValue: 'viewer', items: ITEMS },
    })
    expect(noCount.findAll('.ds-tab__count')).toHaveLength(0)

    const stringCount = mount(Tabs, {
      props: {
        modelValue: 'a',
        items: [
          { value: 'a', label: 'A', count: '12+' },
          { value: 'b', label: 'B' },
        ],
      },
    })
    expect(stringCount.findAll('.ds-tab__count')).toHaveLength(1)
    expect(stringCount.find('.ds-tab__count').text()).toBe('12+')
  })

  it('label 透传 aria-label', () => {
    const wrapper = mount(Tabs, {
      props: { modelValue: 'viewer', items: ITEMS, label: '日志浏览视图' },
    })
    expect(wrapper.find('.ds-tabs').attributes('aria-label')).toBe('日志浏览视图')
  })

  it('dataTest 落到 data-test', () => {
    const wrapper = mount(Tabs, {
      props: { modelValue: 'viewer', items: ITEMS },
    })
    const buttons = wrapper.findAll('button.ds-tab')
    expect(buttons[0].attributes('data-test')).toBe('log-tab-viewer')
    expect(buttons[1].attributes('data-test')).toBe('log-tab-analysis')
    expect(buttons[2].attributes('data-test')).toBeUndefined()
  })

  it('不伪造 ARIA tabs：无 role="tablist"/"tab"、无 tabindex/aria-selected', () => {
    const wrapper = mount(Tabs, {
      props: { modelValue: 'viewer', items: ITEMS, label: '日志浏览视图' },
    })
    expect(wrapper.find('[role="tablist"]').exists()).toBe(false)
    expect(wrapper.find('[role="tab"]').exists()).toBe(false)
    expect(wrapper.findAll('[tabindex]')).toHaveLength(0)
    expect(wrapper.find('[aria-selected]').exists()).toBe(false)
    // 根的唯一角色是按钮组 role="group"（不是 tablist）
    expect(wrapper.attributes('role')).toBe('group')
  })

  it('本地布局 hook 类透传到根（class 落到 .ds-tabs 根）', () => {
    const wrapper = mount(Tabs, {
      props: { modelValue: 'viewer', items: ITEMS },
      attrs: { class: 'log-browser__tabs' },
    })
    const root = wrapper.find('.ds-tabs')
    expect(root.classes()).toContain('log-browser__tabs')
  })
})
