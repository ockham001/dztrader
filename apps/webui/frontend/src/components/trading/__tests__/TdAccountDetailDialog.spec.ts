import { describe, it, expect, afterEach } from 'vitest'
import { DOMWrapper, mount } from '@vue/test-utils'
import TdAccountDetailDialog from '../TdAccountDetailDialog.vue'

/** Modal 已 Teleport 到 body（#1119）：对话框内元素不在 wrapper 内，统一从 document.body 查 */
const bodyDom = () => new DOMWrapper(document.body)

afterEach(() => {
  const leaked = document.body.querySelector('[role="dialog"]')
  document.body.querySelectorAll('.modal-overlay').forEach((el) => el.remove())
  document.body.style.overflow = ''
  expect(leaked, '用例结束时 body 留有残留对话框').toBeNull()
})

// 账户详情弹窗（#889）：复用共用 Modal（焦点陷阱 / 滚动锁 / Esc 都现成），只承载
// 「账户名称 + 本行账户 ID」两行事实。开合状态由四张表各自持有（TradingDataView 用
// v-show 同时挂载四个 tab，状态必须按 tab 隔离）。
describe('TdAccountDetailDialog 账户详情弹窗（#889）', () => {
  const target = { name: '主账户', accountId: 'acc_a' }

  it('target 为空时不渲染（未点开时没有遮罩，也不占焦点）', () => {
    const wrapper = mount(TdAccountDetailDialog, { props: { target: null } })
    expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)
    wrapper.unmount()
  })

  it('打开时同时展示账户名称与本行账户 ID（不离开表格、不导出）', () => {
    const wrapper = mount(TdAccountDetailDialog, { props: { target } })
    expect(bodyDom().get('.ds-dialog__title').text()).toBe('账户详情')
    expect(bodyDom().get('[data-test="td-account-detail-name"]').text()).toBe('主账户')
    expect(bodyDom().get('[data-test="td-account-detail-id"]').text()).toBe('acc_a')
    wrapper.unmount()
  })

  it('关闭按钮只发 close（开合状态由四表持有，本组件无状态）', async () => {
    const wrapper = mount(TdAccountDetailDialog, { props: { target } })
    await bodyDom().get('.ds-dialog__close').trigger('click')
    expect(wrapper.emitted('close')).toHaveLength(1)
    wrapper.unmount()
  })
})
