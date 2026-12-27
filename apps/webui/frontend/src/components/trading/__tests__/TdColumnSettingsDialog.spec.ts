import { describe, it, expect, afterEach } from 'vitest'
import { DOMWrapper, mount } from '@vue/test-utils'
import TdColumnSettingsDialog from '../TdColumnSettingsDialog.vue'
import type { TdListColumn } from '@/composables/tdListTab'

/** Modal 已 Teleport 到 body（#1119）：对话框内元素不在 wrapper 内，统一从 document.body 查 */
const bodyDom = () => new DOMWrapper(document.body)

afterEach(() => {
  const leaked = document.body.querySelector('[role="dialog"]')
  document.body.querySelectorAll('.modal-overlay').forEach((el) => el.remove())
  document.body.style.overflow = ''
  expect(leaked, '用例结束时 body 留有残留对话框').toBeNull()
})

// 列设置对话框（#854）：面板内每行 = 复选框（显隐）+ 列名 +「上移 / 下移」。
// 判定重点：
// ① 行的顺序 = 传入的**生效顺序**（含隐藏列），不是 DOM 里硬编码的；
// ② 上移/下移是拖拽的**单指针无障碍替代**（WCAG 2.2 SC 2.5.7）——首/末行的越界按钮禁用，
//    每个按钮有可访问名（图标按钮不得只有图形）；
// ③ 显隐复选框只发事件（呈现与状态分离），状态由列状态对象裁决；
// ④ 恢复默认 / 重置列宽是面板的既有出口（重置列宽此前没有对外出口，#793 遗留）。

const COLUMNS: readonly TdListColumn[] = [
  { key: 'date', label: '日期', className: 'td-order__col', kind: 'date' },
  { key: 'time', label: '时间', className: 'td-order__col', kind: 'time' },
  { key: 'account', label: '账户名称', className: 'td-order__col', kind: 'code' },
  { key: 'accountId', label: '账户 ID', className: 'td-order__col', kind: 'code', hiddenBelow: 'md' },
  { key: 'price', label: '价格', className: 'td-order__col', kind: 'real' },
]

function mountDialog(overrides: Record<string, unknown> = {}) {
  return mount(TdColumnSettingsDialog, {
    props: {
      open: true,
      columns: COLUMNS,
      visibleKeys: COLUMNS.map(column => column.key),
      narrowHiddenKeys: ['accountId'],
      hasWidthOverrides: false,
      ...overrides,
    },
  })
}

describe('TdColumnSettingsDialog 列设置对话框（#854）', () => {
  it('打开时按生效顺序列出全部列（含被隐藏的列），标题为「列设置」', () => {
    const wrapper = mountDialog({ visibleKeys: ['date', 'time'] })
    expect(bodyDom().get('.ds-dialog__title').text()).toBe('列设置')

    const rows = bodyDom().findAll('[data-test^="td-column-row-"]')
    expect(rows).toHaveLength(COLUMNS.length)
    expect(rows.map(row => row.get('.td-columns__label').text().replace('窄屏下不显示', '').trim()))
      .toEqual(['日期', '时间', '账户名称', '账户 ID', '价格'])
    wrapper.unmount()
  })

  it('默认引导文案保留交易数据页口径（含「导出始终包含全部列」）', () => {
    const wrapper = mountDialog()
    expect(bodyDom().get('.td-columns__intro').text())
      .toBe('勾选决定显示哪些列，用上移 / 下移调整顺序；修改立即生效，导出始终包含全部列。')
    wrapper.unmount()
  })

  it('自定义 intro 生效（#1122 仪表盘两表没有导出，替换掉导出承诺）', () => {
    const intro = '勾选决定显示哪些列，用上移 / 下移调整顺序；修改立即生效。'
    const wrapper = mountDialog({ intro })
    const rendered = bodyDom().get('.td-columns__intro').text()
    expect(rendered).toBe(intro)
    expect(rendered).not.toContain('导出')
    wrapper.unmount()
  })

  it('复选框勾选态 = 用户偏好可见集；切换只发事件（不自行改状态）', async () => {
    const wrapper = mountDialog({ visibleKeys: ['date', 'price'] })
    const dateBox = bodyDom().get('[data-test="td-column-visible-date"]')
    const timeBox = bodyDom().get('[data-test="td-column-visible-time"]')
    expect((dateBox.element as HTMLInputElement).checked).toBe(true)
    expect((timeBox.element as HTMLInputElement).checked).toBe(false)

    await timeBox.trigger('change')
    expect(wrapper.emitted('toggle-visible')).toEqual([['time']])
    // 受控呈现：props 未变，勾选态也不应自行翻面
    expect((timeBox.element as HTMLInputElement).checked).toBe(false)
    wrapper.unmount()
  })

  it('每行有可访问名的上移/下移按钮；首行禁用上移、末行禁用下移', async () => {
    const wrapper = mountDialog()
    const upFirst = bodyDom().get('[data-test="td-column-up-date"]')
    const upLast = bodyDom().get('[data-test="td-column-up-price"]')
    const downFirst = bodyDom().get('[data-test="td-column-down-date"]')
    const downLast = bodyDom().get('[data-test="td-column-down-price"]')

    expect(upFirst.attributes('aria-label')).toBe('上移 日期')
    expect(downFirst.attributes('aria-label')).toBe('下移 日期')
    expect(upFirst.attributes('disabled')).toBeDefined()
    expect(upLast.attributes('disabled')).toBeUndefined()
    expect(downFirst.attributes('disabled')).toBeUndefined()
    expect(downLast.attributes('disabled')).toBeDefined()

    await upLast.trigger('click')
    expect(wrapper.emitted('move-up')).toEqual([['price']])
    await downFirst.trigger('click')
    expect(wrapper.emitted('move-down')).toEqual([['date']])
    wrapper.unmount()
  })

  it('窄屏默认隐藏的列在行内有一句说明，其余行没有', () => {
    const wrapper = mountDialog()
    expect(bodyDom().get('[data-test="td-column-row-accountId"]').text()).toContain('窄屏下不显示')
    expect(bodyDom().get('[data-test="td-column-row-date"]').text()).not.toContain('窄屏下不显示')
    wrapper.unmount()
  })

  it('「重置列宽」在没有宽度覆盖时禁用，有覆盖时可点并发事件', async () => {
    const idle = mountDialog()
    const idleButton = bodyDom().get('[data-test="td-column-reset-widths"]')
    expect(idleButton.attributes('disabled')).toBeDefined()
    idle.unmount()

    const overridden = mountDialog({ hasWidthOverrides: true })
    const button = bodyDom().get('[data-test="td-column-reset-widths"]')
    expect(button.attributes('disabled')).toBeUndefined()
    await button.trigger('click')
    expect(overridden.emitted('reset-widths')).toHaveLength(1)
    overridden.unmount()
  })

  it('「恢复默认」直接执行（无二次确认对话框）并只发事件', async () => {
    const wrapper = mountDialog()
    await bodyDom().get('[data-test="td-column-restore-defaults"]').trigger('click')
    expect(wrapper.emitted('restore-defaults')).toHaveLength(1)
    // 没有额外的确认层（对话框数量仍为 1）
    expect(bodyDom().findAll('[role="dialog"]')).toHaveLength(1)
    wrapper.unmount()
  })

  it('关闭：面板底部「关闭」与 Modal 的关闭按钮都发 close；open=false 时不渲染', async () => {
    const wrapper = mountDialog()
    await bodyDom().get('[data-test="td-column-settings-close"]').trigger('click')
    expect(wrapper.emitted('close')).toHaveLength(1)
    await bodyDom().get('.ds-dialog__close').trigger('click')
    expect(wrapper.emitted('close')).toHaveLength(2)
    wrapper.unmount()

    const closed = mountDialog({ open: false })
    expect(bodyDom().find('[role="dialog"]').exists()).toBe(false)
    closed.unmount()
  })

  it('defaultVisible=false 的列仍出现在面板行中且复选框未勾选（#1177：默认隐藏可勾回）；「恢复默认」仍只发事件', async () => {
    const columns: readonly TdListColumn[] = [
      { key: 'account', label: '账户', className: 'td-order__col', kind: 'code' },
      { key: 'longTotal', label: '多总', className: 'td-order__col', kind: 'integer', defaultVisible: false },
      { key: 'shortTotal', label: '空总', className: 'td-order__col', kind: 'integer', defaultVisible: false },
    ]
    const wrapper = mountDialog({ columns, visibleKeys: ['account'], narrowHiddenKeys: [] })
    const rows = bodyDom().findAll('[data-test^="td-column-row-"]')
    expect(rows.map(row => row.get('.td-columns__label').text())).toEqual(['账户', '多总', '空总'])
    expect((bodyDom().get('[data-test="td-column-visible-account"]').element as HTMLInputElement).checked).toBe(true)
    for (const key of ['longTotal', 'shortTotal']) {
      expect(bodyDom().find(`[data-test="td-column-row-${key}"]`).exists()).toBe(true)
      expect((bodyDom().get(`[data-test="td-column-visible-${key}"]`).element as HTMLInputElement).checked)
        .toBe(false)
    }
    // 面板不隐藏隐藏列（否则用户勾不回来）；勾选只发事件，状态由列状态对象裁决
    await bodyDom().get('[data-test="td-column-visible-longTotal"]').trigger('change')
    expect(wrapper.emitted('toggle-visible')).toEqual([['longTotal']])
    await bodyDom().get('[data-test="td-column-restore-defaults"]').trigger('click')
    expect(wrapper.emitted('restore-defaults')).toHaveLength(1)
    wrapper.unmount()
  })
})
