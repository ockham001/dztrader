import { describe, it, expect } from 'vitest'
import { mount } from '@vue/test-utils'
import TableTextCell from '../TableTextCell.vue'

// 共享单元格文本容器（#1175 / ADR 0095）：`.ds-table__cell-text` 负责省略号，内层再按
// 列宽 - 24px 内边距注入 `max-width`。为什么必须是显式 px max-width：table-layout: auto 下
// 只给 td/th 设 width 仍会被 nowrap 文本的 min-content 撑宽（浏览器实测：640px 列会被撑到
// 1000px+，省略号不触发）；内层 max-width 才把该列的 min-content 压到列宽内。
describe('TableTextCell 共享单元格文本容器', () => {
  it('渲染单个 span.ds-table__cell-text，slot 文本原样落入', () => {
    const wrapper = mount(TableTextCell, {
      props: { width: 240 },
      slots: { default: '主账户' },
    })
    const root = wrapper.get('.ds-table__cell-text')
    expect(wrapper.findAll('.ds-table__cell-text')).toHaveLength(1)
    expect(root.element.tagName).toBe('SPAN')
    expect(root.text()).toBe('主账户')
    expect(wrapper.text()).toBe('主账户')
  })

  it('max-width = 列宽 - 24px 内边距（640 → 616；112 → 88；240 → 216）', () => {
    for (const [width, expected] of [[640, '616px'], [112, '88px'], [240, '216px'], [64, '40px']] as const) {
      const wrapper = mount(TableTextCell, { props: { width }, slots: { default: 'x' } })
      const el = wrapper.get('.ds-table__cell-text').element as HTMLElement
      expect(el.style.maxWidth, `width=${width}`).toBe(expected)
    }
  })

  it('列宽小于内边距时 max-width 夹到 0px（不产生负值）', () => {
    const wrapper = mount(TableTextCell, { props: { width: 10 }, slots: { default: 'x' } })
    expect((wrapper.get('.ds-table__cell-text').element as HTMLElement).style.maxWidth).toBe('0px')
  })

  it('宽度 prop 变化同步更新 max-width（覆盖 / 缩放后容器与列宽同源）', async () => {
    const wrapper = mount(TableTextCell, { props: { width: 200 }, slots: { default: '文本' } })
    const el = wrapper.get('.ds-table__cell-text').element as HTMLElement
    expect(el.style.maxWidth).toBe('176px')

    await wrapper.setProps({ width: 1200 })
    expect(el.style.maxWidth).toBe('1176px')
    await wrapper.setProps({ width: 64 })
    expect(el.style.maxWidth).toBe('40px')
  })

  it('horizontalPadding 可调（原生 .ds-table 水平内边距 20px：max-width = 列宽 - 20）', async () => {
    const wrapper = mount(TableTextCell, {
      props: { width: 200, horizontalPadding: 20 },
      slots: { default: '文本' },
    })
    const el = wrapper.get('.ds-table__cell-text').element as HTMLElement
    expect(el.style.maxWidth).toBe('180px')
    await wrapper.setProps({ width: 64 })
    expect(el.style.maxWidth).toBe('44px')
    await wrapper.setProps({ horizontalPadding: 24, width: 200 })
    expect(el.style.maxWidth).toBe('176px')
  })
})
