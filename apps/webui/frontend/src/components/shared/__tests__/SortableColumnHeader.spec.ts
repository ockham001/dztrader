import { describe, it, expect, vi } from 'vitest'
import { defineComponent } from 'vue'
import { mount } from '@vue/test-utils'
import SortableColumnHeader from '../SortableColumnHeader.vue'

// 共享列头排序按钮 + 方向指示（#1369；契约 rest §4「行排序」）：
// ① 单一原生 <button type="button" class="ds-sort-header"> 根，标签 + 方向指示器（aria-hidden）在按钮内；
// ② 三态方向：null（空指示、无 active 类）/ asc（▲）/ desc（▼），`aria-sort` 由外层列头承载（组件不渲染）；
// ③ 与列宽手柄是同级交互控件（不嵌套任何 button / role=button / role=separator），点击 emit sort 并阻止冒泡；
// ④ 默认插槽可覆盖标签内容（仪表盘表头放 TableTextCell）；testId 原样落 data-test。

function mountHeader(props: {
  label?: string
  direction?: 'asc' | 'desc' | null
  testId?: string
} = {}) {
  const wrapper = mount(SortableColumnHeader, {
    props: { label: '合约代码', ...props },
  })
  return { wrapper, root: wrapper.get('.ds-sort-header') }
}

describe('SortableColumnHeader 共享列头排序按钮', () => {
  it('渲染原生 button 根：类型 button、类名、标签与空指示器；不渲染 aria-sort', () => {
    const { wrapper, root } = mountHeader()
    expect(wrapper.findAll('.ds-sort-header')).toHaveLength(1)
    expect(root.element.tagName).toBe('BUTTON')
    expect(root.attributes('type')).toBe('button')
    expect(root.classes()).toEqual(['ds-sort-header'])
    expect(root.classes()).not.toContain('ds-sort-header--active')
    expect(root.attributes('title')).toBe('点击排序：升序 → 降序 → 默认')
    // 无 testId 时不渲染 data-test（不留空属性）
    expect(root.attributes('data-test')).toBeUndefined()
    // 可访问名 = 可见标签（指示器 aria-hidden）；不额外挂 aria-label
    expect(root.attributes('aria-label')).toBeUndefined()
    expect(root.get('.ds-sort-header__label').text()).toBe('合约代码')
    const indicator = root.get('.ds-sort-header__indicator')
    expect(indicator.text()).toBe('')
    expect(indicator.attributes('aria-hidden')).toBe('true')
    // aria-sort 只能挂在列头语义上，由外层 th / [role=columnheader] 承载
    expect(root.attributes('aria-sort')).toBeUndefined()
    expect(wrapper.find('[aria-sort]').exists()).toBe(false)
    // 不与列宽手柄嵌套（组件内没有交互控件后代）
    expect(wrapper.element.querySelectorAll('button, [role="button"], [role="separator"]')).toHaveLength(0)
  })

  it('方向指示：asc → ▲ 且加 active 类；desc → ▼；null → 空指示并移除 active；随 props 响应', async () => {
    const { wrapper, root } = mountHeader({ direction: 'asc' })
    expect(root.get('.ds-sort-header__indicator').text()).toBe('▲')
    expect(root.classes()).toContain('ds-sort-header--active')

    await wrapper.setProps({ direction: 'desc' })
    expect(root.get('.ds-sort-header__indicator').text()).toBe('▼')
    expect(root.classes()).toContain('ds-sort-header--active')

    await wrapper.setProps({ direction: null })
    expect(root.get('.ds-sort-header__indicator').text()).toBe('')
    expect(root.classes()).not.toContain('ds-sort-header--active')
    // 标签文本不随方向变化（排序状态只在指示器与列头 aria-sort 上表达）
    expect(root.get('.ds-sort-header__label').text()).toBe('合约代码')
  })

  it('testId 落到 data-test；仅按钮带 data-test（指示器 / 标签不带测试钩子）', () => {
    const { root } = mountHeader({ testId: 'dashboard-positions-sort-instrument' })
    expect(root.attributes('data-test')).toBe('dashboard-positions-sort-instrument')
    expect(root.get('.ds-sort-header__label').attributes('data-test')).toBeUndefined()
    expect(root.get('.ds-sort-header__indicator').attributes('data-test')).toBeUndefined()
  })

  it('点击 emit sort 一次并阻止冒泡（不触发外层表头点击 / 列宽拖拽区域）', async () => {
    const sortSpy = vi.fn()
    const parentSpy = vi.fn()
    const Host = defineComponent({
      components: { SortableColumnHeader },
      setup: () => ({ sortSpy, parentSpy }),
      template: '<div class="host" @click="parentSpy"><SortableColumnHeader label="价格" @sort="sortSpy" /></div>',
    })
    const host = mount(Host)
    await host.get('.ds-sort-header').trigger('click')
    expect(sortSpy).toHaveBeenCalledTimes(1)
    expect(parentSpy).not.toHaveBeenCalled()
    // 原生 button：type=button 不参与表单提交、可键盘聚焦（未显式设 tabindex）
    const button = host.get('.ds-sort-header')
    expect(button.attributes('tabindex')).toBeUndefined()
  })

  it('默认插槽可覆盖标签内容（如 TableTextCell），指示器仍由组件渲染', () => {
    const wrapper = mount(SortableColumnHeader, {
      props: { label: '账户', direction: 'desc' },
      slots: { default: '<span class="custom-label">账户名称</span>' },
    })
    const root = wrapper.get('.ds-sort-header')
    expect(root.get('.ds-sort-header__label .custom-label').text()).toBe('账户名称')
    expect(root.get('.ds-sort-header__label').text()).toBe('账户名称')
    expect(root.get('.ds-sort-header__indicator').text()).toBe('▼')
  })

  it('按钮是单一根元素（无多余包裹），可被挂进 th / span 作为同级节点', () => {
    const wrapper = mount(SortableColumnHeader, { props: { label: '状态' } })
    expect(wrapper.element.tagName).toBe('BUTTON')
    // 根元素即 .ds-sort-header（无注释/文本哨兵外的额外节点）
    expect(wrapper.element.className).toBe('ds-sort-header')
  })
})
