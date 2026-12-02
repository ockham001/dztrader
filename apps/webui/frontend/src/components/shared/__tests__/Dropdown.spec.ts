import { describe, it, expect } from 'vitest'
import { mount } from '@vue/test-utils'
import Dropdown, { type DropdownItem } from '../Dropdown.vue'

// Dropdown 的条目状态（#554：账户下拉需要「不可选但可见 + 带原因」的条目）。
// 只断言对外可观察行为：渲染、选中 emit、禁用项不可选中；样式细节由 stylelint/DESIGN 管。

const ITEMS: DropdownItem[] = [
  { value: 'a', label: '账户 A' },
  { value: 'b', label: '账户 B（未登录）', disabled: true },
]

describe('Dropdown 条目状态', () => {
  it('渲染全部条目（禁用项也展示，供用户看到原因）', () => {
    const wrapper = mount(Dropdown, { props: { items: ITEMS, modelValue: 'a' } })
    const labels = wrapper.findAll('.ds-dropdown__item').map(item => item.text())
    expect(labels).toEqual(['账户 A', '账户 B（未登录）'])
  })

  it('点击可选条目 emit update:modelValue 并关闭菜单', async () => {
    const wrapper = mount(Dropdown, { props: { items: ITEMS, modelValue: '' } })
    await wrapper.get('.ds-dropdown__trigger').trigger('click')
    await wrapper.findAll('.ds-dropdown__item')[0].trigger('click')

    expect(wrapper.emitted('update:modelValue')?.[0]).toEqual(['a'])
    expect(wrapper.find('.ds-dropdown').classes()).not.toContain('is-open')
  })

  it('禁用条目：原生 disabled + aria-disabled，点击不产生选中 emit', async () => {
    const wrapper = mount(Dropdown, { props: { items: ITEMS, modelValue: 'a' } })
    await wrapper.get('.ds-dropdown__trigger').trigger('click')
    const disabled = wrapper.findAll('.ds-dropdown__item')[1]
    expect(disabled.attributes('disabled')).toBeDefined()
    expect(disabled.attributes('aria-disabled')).toBe('true')

    await disabled.trigger('click')
    expect(wrapper.emitted('update:modelValue')).toBeUndefined()
  })

  it('选中禁用条目的值（如预填了一个未就绪账户）时仍展示其标签，界面不空白', () => {
    const wrapper = mount(Dropdown, { props: { items: ITEMS, modelValue: 'b' } })
    expect(wrapper.get('.ds-dropdown__trigger').text()).toContain('账户 B（未登录）')
  })
})
