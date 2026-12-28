import { describe, it, expect } from 'vitest'
import { mount } from '@vue/test-utils'
import TdAccountCell from '../TdAccountCell.vue'

// 账户名称单元格（#889）：账户名称单元格是表格内可发现账户 ID 的详情入口（#1233 已取消窄屏
// 隐藏账户 ID 列，该入口保留）——名称本身是原生按钮（可聚焦 / 键盘可触发 / 读屏有名称），
// 点击后由四表在**行外**渲染同一个详情弹窗（虚拟滚动行内不放模态）。
describe('TdAccountCell 账户名称单元格（#889）', () => {
  it('名称是原生按钮：可聚焦、读屏名称说明可查看账户 ID', () => {
    const wrapper = mount(TdAccountCell, { props: { name: '主账户', accountId: 'acc_a' } })
    const button = wrapper.get('button')
    expect(button.attributes('type')).toBe('button')
    expect(button.text()).toBe('主账户')
    expect(button.attributes('aria-label')).toBe('查看账户 主账户 的账户 ID')
    // 桌面端悬停路径给同一句说明；触摸 / 键盘走点击（不只依赖悬停）
    expect(button.attributes('title')).toBe('查看账户 主账户 的账户 ID')
    wrapper.unmount()
  })

  it('点击发出 open（名称 + 行内 account_id），不自行查询或弹窗', async () => {
    const wrapper = mount(TdAccountCell, { props: { name: '主账户', accountId: 'acc_a' } })
    await wrapper.get('button').trigger('click')
    expect(wrapper.emitted('open')).toEqual([[{ name: '主账户', accountId: 'acc_a' }]])
    expect(wrapper.find('[role="dialog"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('父级传入的单元格类 / 列宽样式落到根按钮上（四表共用同一列布局）', () => {
    const wrapper = mount(TdAccountCell, {
      props: { name: '主账户', accountId: 'acc_a' },
      attrs: { class: 'td-order__col td-order__col--account', style: { width: '120px', order: 3 } },
    })
    const button = wrapper.get('button')
    expect(button.classes()).toContain('td-order__col--account')
    expect((button.element as HTMLElement).style.width).toBe('120px')
    expect((button.element as HTMLElement).style.order).toBe('3')
    wrapper.unmount()
  })
})
